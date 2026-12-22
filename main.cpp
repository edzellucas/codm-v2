/*
 * codm_tex v2 - Flat + No Grass + Box Loot Zygisk module for Call of Duty: Mobile
 *
 * Installs PLT hooks (LSPlt) on the Unity renderer (libunity.so) to:
 *   - remove grass and foliage at every distance
 *   - keep the Box Loot device spoof (PowerVR GE8320 / 2 GB), no PVRTC
 *   - apply Flat Extreme to 512 px and smaller world textures
 *   - keep big-atlas LODs at 128 px so operator/enemy models stay visible
 *     at normal engagement range
 *   - keep scopes, menus, operators, buildings and loot intact
 *   - record frame-time, freeze, thread and CPU-core diagnostics
 *
 * Settings are plain text files in the game's data directory (see the *F
 * macros below). The look is fixed: Flat Extreme + No Grass, no WebUI.
 */
#include <cstdarg>
#include <cerrno>
#include <jni.h>
#include <dlfcn.h>
#include <unistd.h>
#include <time.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <cstdint>
#include <thread>
#include <mutex>
#include <atomic>
#include <algorithm>
#include <vector>
#include <set>
#include <map>
#include <string>
#include <EGL/egl.h>
#include <android/native_window.h>
#include <android/dlext.h>
#include <android/log.h>
#include <sys/stat.h>
#include <GLES3/gl3.h>
#include "zygisk.hpp"
#include "lsplt.hpp"

#ifndef RUSAGE_THREAD
#define RUSAGE_THREAD 1
#endif

/* One place for the version. Keep in sync with module.prop (bump +1 every update). */
#define VERSION "v2.0"
#define PKG "com.garena.game.codm"
/* v0.40: the settings folder is chosen at run time. A clone (Dual Apps, work profile, user 999) keeps its data
   under /data/user/<id>/<pkg>, which the old hard-coded /data/data/<pkg> path does not reach. */
#define DEFAULT_DIR "/data/data/" PKG "/files/"
static char g_dir[320] = DEFAULT_DIR;
static char g_app_dir[256] = "";            /* app_data_dir given by Zygisk in preAppSpecialize (without trailing slash) */
static const char *P(const char *name) {    /* ring of buffers so rename(P(a), P(b)) is safe */
    static thread_local char buf[8][400];
    static thread_local unsigned idx = 0;
    char *b = buf[idx++ & 7];
    snprintf(b, 400, "%s%s", g_dir, name);
    return b;
}
static void set_dir(const char *app_data_dir) {
    if (app_data_dir && app_data_dir[0] == '/' && strlen(app_data_dir) < 240) {
        char cand[320];
        size_t n = strlen(app_data_dir);
        while (n > 1 && app_data_dir[n - 1] == '/') n--;
        snprintf(cand, sizeof cand, "%.*s/files/", (int)n, app_data_dir);
        if (access(cand, W_OK) == 0) { snprintf(g_dir, sizeof g_dir, "%s", cand); return; }
        if (access(DEFAULT_DIR, W_OK) == 0) { snprintf(g_dir, sizeof g_dir, "%s", DEFAULT_DIR); return; }
        snprintf(g_dir, sizeof g_dir, "%s", cand);      /* neither is writable: report the one the game really owns */
        return;
    }
    snprintf(g_dir, sizeof g_dir, "%s", DEFAULT_DIR);
}
#define LOGF P("codm_tex.log")
#define TEXLOGF P("tex_seen.log")   /* full texture upload log: fmt,w,h,lv,path — capped at TEXLOG_MAX lines */
static constexpr int TEXLOG_MAX = 3000;
static std::atomic<int> g_texlog_n{0};
static FILE *tlf = nullptr;
static std::mutex tlf_mtx;

/* Write one line to tex_seen.log. Called from tex_post for every texture upload.
   Format: TAG fmt=0x%x w=%d h=%d lv=%d
   TAG is one of: GRASS SMOKE SCOPE SKIP FLAT STYLE NEAR TESTTEX PASS
   File is truncated when it hits TEXLOG_MAX lines so it doesn't grow unbounded. */
static void texlog(const char *tag, int fmt, int w, int h, int lv) {
    int n = ++g_texlog_n;
    std::lock_guard<std::mutex> lk(tlf_mtx);
    if (n == 1) {
        /* Fresh session — truncate old log */
        if (tlf) { fclose(tlf); tlf = nullptr; }
        tlf = fopen(TEXLOGF, "w");
    }
    if (n > TEXLOG_MAX) return;
    if (!tlf) tlf = fopen(TEXLOGF, "a");
    if (!tlf) return;
    fprintf(tlf, "%-10s fmt=0x%04x w=%-5d h=%-5d lv=%d\n", tag, fmt, w, h, lv);
    fflush(tlf);
}
#define CFGF P("bias.txt")
#define FPSF P("fps.txt")
#define SCLF P("scale.txt")
#define MODEF P("mode.txt")
#define FZF P("fz.txt")
#define THF P("th.txt")
#define COREF P("core.txt")
#define NEARF P("near.txt")
#define BLKF P("blk.txt")
#define MINF P("minsz.txt")
#define DLYF P("delay.txt")
#define SKIPF P("skip.txt")
#define BLOFFF P("bltoff.txt")
#define STYF P("style.txt")
#define SEDF P("sedge.txt")
#define FLATF P("flat.txt")
/* v1.2 hidden tuning for the big-atlas Flat rule (buildings). Not part of the fixed
   look and never rewritten on launch: missing files keep the defaults below. */
#define FLATMINF P("flatmin.txt")   /* smallest edge that gets the coarse-atlas rule (0 = off) */
#define FLATMAXF P("flatmax.txt")   /* largest edge that gets it (0 = no upper limit) */
#define FLATTGTF P("flattgt.txt")   /* remaining edge in px for those atlases (0 = use Flat strength) */
#define FLATGATEF P("flatgate.txt") /* 1 = apply Flat only after a match starts (keeps the lobby detailed) */
#define TTEXF P("testtex.txt")
#define TTSZF P("ttsize.txt")
#define TTSMF P("ttsm.txt")
#define HDLYF P("hookdelay.txt")
#define FGLF P("forcegl.txt")       /* v0.41: 1 = force OpenGL ES: Vulkan is hidden from libunity so Unity falls back to GLES (default 1) */
#define GRASSF P("nogrss.txt")      /* 1 = remove grass/foliage (push to last mip); 0 = off (default) */
#define LOWQF P("lowq.txt")          /* 1 = apply one extra coarse mip step across active texture modes */
#define SMOKEF P("nosmk.txt")       /* 1 = reduce smoke opacity by flattening alpha-carrying particle textures to last mip; 0 = off (default) */
#define GDRAWF P("gdraw.txt")       /* v0.45: 0 = draw probe logs only | 1 = also skip instanced draws that sample a collapsed grass texture | 2 = skip non-instanced too */
#define GDMINF P("gdmin.txt")       /* v0.45: minimum instance count before an instanced grass draw is skipped */
#define GDCNTF P("gdcnt.txt")       /* v0.45: maximum index count for an instanced grass draw to be considered a tuft clump */
#define GDSZF P("gdsz.txt")         /* v0.45: maximum texture edge for an instanced draw to be skipped as grass */
#define GD2KF P("gd2k.txt")         /* v0.45b: 2048x2048 ETC2 RGBA atlas: 0 = off, 1 = start at mip 2, 2 = collapse */
#define DZF P("dz.txt")             /* v0.45c: 1 = replace small single-mip RGBA foliage uploads with transparent blocks */
#define DZMAXF P("dzmax.txt")       /* v0.45c: largest edge whose RGBA upload may be zeroed */
#define CENSUSF P("census.txt")     /* v0.46: 1 = per-program draw census in codm_tex.log */
#define KILLF P("kill.txt")         /* v0.46: one "program[:mincount]" per line; matching draws are skipped */
#define GKF P("gk.txt")             /* v0.46: shader program id that draws the grass shell (0 = do not skip) */
#define GKWF P("gkw.txt")           /* v0.47: comma-separated name keywords that mark a program as grass (default "grass") */
#define GKW2F P("gkw2.txt")         /* v0.50: comma-separated tokens that must ALL appear in the program names (scrolling field shader) */
#define GKSIGF P("gksig.txt")       /* v0.47: 1 = skip programs whose draw pattern is the grass-shell signature (many tiny batches) */
#define GTEXF P("gtex.txt")         /* v0.48: a program that draws this many quads sampling a tagged grass texture in one window is a grass pass and is skipped from then on (0 = off) */
#define GRCOLF P("grcol.txt")       /* v0.49: 0 = only tag grass textures (never touch them, default) | 1 = legacy mip collapse */
#define DGREENF P("dgreen.txt")     /* v0.51: 1 = landscape draws use a procedural dirt tile instead of green splat textures (no texture data modified) */
#define DTERRALLF P("dterrall.txt") /* v0.54: 1 = swap every landscape ground layer for dirt (kills dry-straw painted grass too) */
#define PSKIPF P("pskip.txt")       /* v0.55c: 1 = drop the straw cutout pass instead of blanking its atlas (fallback) */
#define HSAFEF P("hooksafe.txt")      /* v0.40: 1 = hooks skipped (the previous launch died while hooking); delete the file to retry */
#define STATF P("codm_tex.status")   /* small key=value status file: how far the module got (written by the game process) */
#define FULLF P("fullsize.txt")      /* largest landscape window size ever seen (so a window shrunk by something else is never taken as "native") */
#define SCRASHF P("scale_crash.txt")   /* marker: written before render scale is applied, cleared after 120 good frames */

static std::mutex mu;
static FILE *lf = nullptr;
static long lf_bytes = 0;
#define LOG_CAP_BYTES (2L * 1024 * 1024)
static void L(const char *fmt, ...) {
    std::lock_guard<std::mutex> g(mu);
    if (lf && lf_bytes > LOG_CAP_BYTES) {          /* keep shared reports small: start the log over */
        fclose(lf); lf = fopen(LOGF, "w"); lf_bytes = 0;
        if (lf) fputs("=== log truncated (2 MB cap) ===\n", lf);
    }
    if (!lf) { lf = fopen(LOGF, "a"); if (lf) { fseek(lf, 0, SEEK_END); lf_bytes = ftell(lf); } }
    if (!lf && access(LOGF, F_OK) == 0) {          /* file exists but the game cannot append (e.g. created by root): replace it, the folder is ours */
        unlink(LOGF);
        lf = fopen(LOGF, "a"); lf_bytes = 0;
        if (lf) fputs("=== log file was not writable by the game; recreated ===\n", lf);
    }
    va_list a; va_start(a, fmt);
    if (!lf) {                                     /* log file unavailable: make it visible in logcat instead */
        __android_log_vprint(ANDROID_LOG_INFO, "codm_tex", fmt, a);
        va_end(a);
        return;
    }
    int n = vfprintf(lf, fmt, a);
    va_end(a);
    if (n > 0) lf_bytes += n;
    fflush(lf);
}

/* ---------- Status file (codm_tex.status) ----------
   The log can be missing, truncated or unreadable; this tiny file is rewritten atomically
   (tmp + rename) at every stage so the status file can tell "module never ran" from "ran, 0 applied". */
static std::mutex st_mu;
static std::map<std::string, std::string> st_kv;
static std::atomic<int> g_hook_state{0};   /* 0 = no hooks yet, 1 = CommitHook ok, 2 = CommitHook failed */
static void st_set(const char *k, const std::string &v) {
    std::lock_guard<std::mutex> g(st_mu);
    st_kv[k] = v;
    st_kv["updated"] = std::to_string((long long)time(nullptr));
    const std::string tmp = std::string(STATF) + ".tmp";
    FILE *f = fopen(tmp.c_str(), "w");
    if (!f) { unlink(tmp.c_str()); f = fopen(tmp.c_str(), "w"); }   /* leftover root-owned .tmp: the folder is the game's, replace it */
    if (!f) {
        static std::atomic<int> warned{0};
        if (!warned.exchange(1)) __android_log_print(ANDROID_LOG_WARN, "codm_tex", "%s status file not writable errno=%d", VERSION, errno);
        return;
    }
    for (auto &kv : st_kv) fprintf(f, "%s=%s\n", kv.first.c_str(), kv.second.c_str());
    fclose(f);
    chmod(tmp.c_str(), 0666);
    rename(tmp.c_str(), STATF);
}
static void st_seti(const char *k, long long v) { st_set(k, std::to_string(v)); }

/* ---------- Original-function safety net (v0.37) ----------
   Every hook calls the "original" through a pointer that LSPlt (or wrap()) fills in. If that pointer is
   still null, or points back at our own hook (another injector chained through us), the old code either
   dropped the GL/EGL call or recursed. orig_or() resolves the real system function instead and caches it. */
static void *real_sym(const char *n) {
    void *p = dlsym(RTLD_DEFAULT, n);
    if (p) return p;
    static std::atomic<int> misses{0};
    if (misses.load() >= 64) return nullptr;      /* symbol really is not there: stop probing on every GL call */
    misses++;
    static const char *libs[] = {"libEGL.so", "libGLESv3.so", "libGLESv2.so", "libandroid.so"};
    for (const char *l : libs) {
        void *h = dlopen(l, RTLD_NOW);
        if (h && (p = dlsym(h, n))) return p;
    }
    return nullptr;
}
/* v0.38: a stored "original" that is not inside any loaded library (for example a trampoline in a /memfd: region that
   another injector later unmapped) must never be called: that is a SEGV_ACCERR. Such pointers are replaced by the
   real system symbol. dladdr() is only run once per distinct pointer; good pointers are cached. */
static std::atomic<void *> g_okp[96];
static std::atomic<int> g_okn{0};
static bool ptr_ok(void *p) {
    if (!p) return false;
    int n = std::min(g_okn.load(), 96);
    for (int i = 0; i < n; i++) if (g_okp[i].load() == p) return true;
    Dl_info di;
    if (!dladdr(p, &di) || !di.dli_fname) return false;
    int i = g_okn.fetch_add(1);
    if (i < 96) g_okp[i] = p;
    return true;
}
template <class F> static F orig_or(F &slot, const char *name, F self) {
    F f = slot;
    if (f && f != self) {
        if (ptr_ok((void *)f)) return f;
        static std::atomic<int> warned{0};
        if (warned++ < 20) L("CHAINFIX %s: original %p is outside every loaded library (foreign/memfd hook?) -> using the system symbol\n", name, (void *)f);
        slot = nullptr;
    }
    void *p = real_sym(name);
    if (p && p != (void *)self) { slot = (F)p; return (F)p; }
    return nullptr;
}
static void maps_report(const char *tag);    /* defined below: lists non-system executable mappings (other injectors) */
static void chain_report(const char *tag);   /* defined below: who owns the "original" function behind each of our hooks */

/* ---------- Render scale and mip bias ---------- */
static std::atomic<int> g_scale{0};        /* 0 = off, 20-99 = percent of native resolution */
static std::atomic<int> g_scale_marked{0}; /* 1 once scale_crash.txt has been written this session */
static std::atomic<int> g_bias{0};
static std::atomic<int> g_applied{0};
static void (*real_tp)(GLenum, GLenum, GLint) = nullptr;

static bool is_cmp(GLenum f) {
    return (f >= 0x9270 && f <= 0x9279) || (f >= 0x93b0 && f <= 0x93dd);
}

/* ---------- Pixel Blocks (near.txt, blk.txt) ---------- */
/* near.txt: 0 = off, 1 = on (default). Only used by the Pixel Blocks path.
   Textures that get a raised base level are also switched to NEAREST
   filtering, which is what produces the mosaic look. */
static std::atomic<int> g_near{1};
static std::atomic<int> g_blk{0};       /* blk.txt: target edge length in px per texture; 0 = fall back to bias.txt */
static std::atomic<int> g_flagged{0}, g_forced{0}, g_smp{0};
static const GLuint MAXTEX = 1u << 18;
static std::atomic<uint8_t> g_tf[1u << 18];        /* 1 = NEAREST filtering is forced on this texture */
static std::atomic<uint8_t> g_sp[1u << 18];        /* 1 = scope/reticle atlas — h_tp must never alter its filter */
static std::atomic<uint8_t> g_sp_soft[1u << 18];   /* 1 = protection came from the ambiguous direct-upload path (512x512 ETC2) */
static std::atomic<uint8_t> g_stored[1u << 18];    /* 1 = glTexStorage2D already processed this texture */
static std::atomic<uint8_t> g_gr[1u << 18];        /* 1 = grass-collapsed: base/max level must stay pinned */
static std::atomic<uint8_t> g_grbase[1u << 18];    /* pinned base level for a collapsed grass texture */
/* v1.2: deferred Flat. Textures uploaded while the home lobby is showing are only marked
   here; the mip lock is applied on their first in-match draw, so lobby art stays detailed. */
static std::atomic<uint8_t> g_fpend[1u << 18];     /* 1 = Flat is armed, waiting for an in-match draw */
static std::atomic<uint8_t> g_fbase[1u << 18];     /* mip level to pin when it is applied */
static std::atomic<int> g_fpendn{0};               /* number of armed textures */
/* v0.45 draw probe: size/format of every texture, indexed by texture name like g_gr.
   The draw hooks use this to report which texture an instanced draw is sampling, which
   is how the surviving mesh grass gets identified (its own texture is never collapsed). */
static std::atomic<uint16_t> g_mtw[1u << 18];
static std::atomic<uint16_t> g_mth[1u << 18];
static std::atomic<uint16_t> g_mtfmt[1u << 18];
static std::atomic<uint8_t>  g_mtlv[1u << 18];
static std::atomic<int> g_gdraw{0};   /* baked off: aggressive grass draw skipping caused black blobs */
static std::atomic<int> g_gdmin{16};  /* gdmin.txt: see GDMINF */
static std::atomic<int> g_gdcnt{800}; /* gdcnt.txt: see GDCNTF */
static std::atomic<int> g_gdsz{256};  /* gdsz.txt: see GDSZF */
static std::atomic<int> g_gd2k{0};    /* gd2k.txt: see GD2KF */
static std::atomic<int> g_dz{0};      /* baked off */
static std::atomic<int> g_dzmax{256};
static std::atomic<int> g_census{0};  /* baked off */
static std::atomic<int> g_khit{0};
static std::atomic<int> g_gk{0};      /* baked off */
static std::atomic<int> g_gkhit{0};   /* draws dropped by the grass program rule */
static std::atomic<int> g_kwhit{0};   /* v0.47: draws dropped because the program name matched gkw.txt */
static std::atomic<int> g_gksig{0};   /* v0.47: gksig.txt — skip programs with the grass-shell draw signature */
static std::atomic<int> g_sighit{0};  /* v0.47: draws dropped by the signature rule */
static std::atomic<int> g_pskiphit{0};/* v0.55c: straw cutout draws dropped by pskip.txt */
static std::atomic<int> g_curprog_grass{0};  /* v0.47: current program's names matched the keyword */
static std::atomic<int> g_gtexthr{0};  /* v0.50: gtex.txt — broad behaviour rule is OFF by default; 0 = off */
static std::atomic<int> g_grcol{0};     /* v0.49: grcol.txt — 0 = tag only, 1 = collapse texture (legacy) */
static std::atomic<int> g_dgreen{1};    /* baked on: swap green landscape splat textures for dirt */
static std::atomic<int> g_dterrall{0};  /* v0.54: dterrall.txt — swap all landscape layer textures for dirt (OFF: it reddens Farm) */
static std::atomic<int> g_pskip{0};     /* v0.55c: pskip.txt — drop the straw cutout pass instead of blanking its atlas */
static std::atomic<int> g_dgn_tex{0};   /* v0.51: textures flagged green */
static std::atomic<int> g_dgn_swap{0};  /* v0.51: landscape draws that used the dirt tile */
static std::atomic<uint8_t> g_green[1u << 18];  /* v0.51: 1 = ETC2 texture whose average colour is green */
static std::atomic<uint8_t> g_smoked[1u << 18]; /* v0.52c: 1 = smoke collapse already applied after seeing the pixels */
static std::atomic<uint8_t> g_terr[1u << 18];   /* v0.51: 0 = unknown, 1 = landscape shader, 2 = other */
/* v0.52: low 2 bits hold the field-rule result (1 = scrolling field, 2 = other), the upper
   6 bits hold the rule epoch. Editing gkw2 or relinking the program invalidates the entry
   without a 256 KB sweep. */
static std::atomic<uint8_t> g_fieldp[1u << 18];
static std::atomic<uint8_t> g_cardp[1u << 18];   /* v0.53: same epoch scheme for the card-program rule */
static std::atomic<uint8_t> g_cardm[1u << 18];   /* v0.53b: card program whose unit 0 is the visible albedo */
static std::atomic<uint8_t> g_prepp[1u << 18];   /* v0.55c: minimal instanced alpha-cutout program (grass depth pass) */
static std::atomic<uint8_t> g_gatlas[1u << 18];  /* v0.55c: texture bound by the _GrassVertexProperties colour pass */
static std::atomic<int> g_rule_epoch{1};
static std::atomic<int> g_fhit{0};      /* v0.52: field draws where a green card was blanked */
static std::atomic<int> g_fmiss{0};     /* v0.52: field draws kept because no green card was bound */
static std::atomic<int> g_fmain{0};     /* v0.53b: card draws whose unit 0 albedo was blanked unconditionally */
static std::atomic<int> g_fprep{0};     /* v0.55c: straw depth-pass draws whose grass atlas was blanked */
static std::atomic<uint32_t> g_avg[1u << 18];   /* v0.52: average colour (r<<16|g<<8|b) of an ETC2 texture, for logs */
static std::atomic<int> g_texhit{0};    /* v0.48: draws dropped by the grass-texture program list */
static std::atomic<int> g_draws{0}, g_dskip{0}, g_dprobe{0};  /* v0.45 draw probe counters */
static std::atomic<int> g_nogrss{1};               /* baked on: grass/foliage texture blanking */
static std::atomic<int> g_lowq{0};                  /* lowq.txt: independent low-quality modifier */
static std::atomic<int> g_nosmk{1};               /* baked on: flatten smoke/particle alpha textures */
static thread_local GLuint tl_bound[32];
static thread_local GLuint tl_arr[32];   /* v0.45: GL_TEXTURE_2D_ARRAY binding per unit */
static thread_local int tl_unit = 0;

#ifndef GL_TEXTURE_2D_ARRAY
#define GL_TEXTURE_2D_ARRAY 0x8C1A
#endif

/* v0.45: remember size/format/lv for a texture name so the draw probe can describe it. */
static void tmeta_set(GLuint id, GLsizei w, GLsizei h, GLenum fmt, GLsizei lv) {
    if (id == 0 || id >= MAXTEX) return;
    g_mtw[id] = (uint16_t)(w < 0 ? 0 : (w > 65535 ? 65535 : w));
    g_mth[id] = (uint16_t)(h < 0 ? 0 : (h > 65535 ? 65535 : h));
    g_mtfmt[id] = (uint16_t)((uint32_t)fmt & 0xFFFF);
    g_mtlv[id] = (uint8_t)(lv < 0 ? 0 : (lv > 255 ? 255 : lv));
}

static void (*o_act)(GLenum) = nullptr;
static void h_act(GLenum u) {
    int i = (int)u - 0x84C0;
    tl_unit = (i >= 0 && i < 32) ? i : 0;
    if (auto f = orig_or(o_act, "glActiveTexture", h_act)) f(u);
}

static void (*o_bind)(GLenum, GLuint) = nullptr;
static void h_bind(GLenum t, GLuint id) {
    if (t == GL_TEXTURE_2D) tl_bound[tl_unit] = id;
    else if (t == GL_TEXTURE_2D_ARRAY) tl_arr[tl_unit] = id;
    if (auto f = orig_or(o_bind, "glBindTexture", h_bind)) f(t, id);
}

static void defer_drop(GLuint id);
static void (*o_del)(GLsizei, const GLuint *) = nullptr;
static void h_del(GLsizei n, const GLuint *ids) {
    if (ids) {
        for (GLsizei i = 0; i < n; i++) {
            if (ids[i] < MAXTEX) { g_tf[ids[i]] = 0; g_sp[ids[i]] = 0; g_sp_soft[ids[i]] = 0; g_stored[ids[i]] = 0; g_gr[ids[i]] = 0; g_grbase[ids[i]] = 0; g_green[ids[i]] = 0; g_smoked[ids[i]] = 0; g_gatlas[ids[i]] = 0; if (g_fpend[ids[i]].exchange(0)) g_fpendn.fetch_sub(1); }
            defer_drop(ids[i]);
            for (int u = 0; u < 32; u++) if (tl_bound[u] == ids[i]) tl_bound[u] = 0;
        }
    }
    if (auto f = orig_or(o_del, "glDeleteTextures", h_del)) f(n, ids);
}

/* ---------- Detail Cut (style.txt: 0 = off, 1-4 = minimum LOD; sedge.txt: 1 = NEAREST magnification) ---------- */
/* ---------- Flat (flat.txt: 0 = off, 1-4 = strength) ----------
   Locks a texture to its smallest mip levels so it renders as a near-solid color. */
static std::atomic<int> g_style{0};
static std::atomic<int> g_sedge{1};
static std::atomic<int> g_flat{4};        /* baked: Flat Extreme, old CODMxROBLOX blocky look */
static std::atomic<int> g_flatmin{1024};
static std::atomic<int> g_flatmax{0};
static std::atomic<int> g_flattgt{8};     /* baked: coarse big-atlas blocks, no config file needed */
static std::atomic<int> g_flatgate{0};    /* baked: apply Flat immediately; current CODM shaders never trigger the match gate */
static std::atomic<int> g_inmatch{0};     /* v1.2: set by the first terrain draw, never cleared */
static std::atomic<int> g_ttsize{0};   /* ttsize.txt: -2 = base level only (shimmers) | -1 = mips capped at level 3 | 0 = normal | 1-3 = coarser pixels (2x, 4x, 8x) */
static std::atomic<int> g_ttsm{0};     /* ttsm.txt: 0 = sharp | 1 = soft blend between mip levels */
static std::atomic<int> g_forcegl{1};  /* v0.41: forcegl.txt 1 = hide Vulkan from libunity (every effect here needs OpenGL ES) */
static std::atomic<int> g_vk_blocked{0}; /* how many Vulkan loads / lookups were refused */
static std::atomic<int> g_testtex{0};  /* baked off: Flat Extreme is the blocky look, not pixel grid */
#define TEX_MIN_LOD 0x813A
#define TEX_MAX_LEVEL 0x813D
#define TEX_ANISO 0x84FE
#ifndef GL_NEAREST_MIPMAP_NEAREST
#define GL_NEAREST_MIPMAP_NEAREST 0x2700
#endif

#ifndef GL_NEAREST_MIPMAP_LINEAR
#define GL_NEAREST_MIPMAP_LINEAR 0x2702
#endif
#ifndef GL_LINEAR_MIPMAP_NEAREST
#define GL_LINEAR_MIPMAP_NEAREST 0x2701
#endif

/* v0.51: constants the host-test GL stub does not carry. Values are the standard GLES ones. */
#ifndef GL_TEXTURE0
#define GL_TEXTURE0 0x84C0
#endif
#ifndef GL_RGBA
#define GL_RGBA 0x1908
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_UNSIGNED_BYTE
#define GL_UNSIGNED_BYTE 0x1401
#endif
#ifndef GL_LINEAR
#define GL_LINEAR 0x2601
#endif
#ifndef GL_TEXTURE_WRAP_S
#define GL_TEXTURE_WRAP_S 0x2802
#endif
#ifndef GL_TEXTURE_WRAP_T
#define GL_TEXTURE_WRAP_T 0x2803
#endif
#ifndef GL_REPEAT
#define GL_REPEAT 0x2901
#endif
#ifndef GL_LINEAR_MIPMAP_LINEAR
#define GL_LINEAR_MIPMAP_LINEAR 0x2703
#endif
/* Min/mag filters for True Pixelated, derived from ttsize and ttsm */
static void tt_filters(GLint &mn, GLint &mg) {
    int sz = g_ttsize.load(), sm = g_ttsm.load();
    bool nomip = sz <= -2;
    if (sm >= 1) { mn = nomip ? GL_NEAREST : GL_NEAREST_MIPMAP_LINEAR; mg = GL_NEAREST; }
    else              { mn = nomip ? GL_NEAREST : GL_NEAREST_MIPMAP_NEAREST; mg = GL_NEAREST; }
}

static void h_tp(GLenum t, GLenum p, GLint v) {
    int st = g_style.load();
    int fl = g_flat.load();
    int tt = g_testtex.load();
    if ((st > 0 || fl > 0 || tt > 0) && p == TEX_ANISO && v > 1) v = 1;
    /* Grass lock: once a texture has been collapsed to its last mip, the game must not
       be able to point BASE_LEVEL / MAX_LEVEL back at the full-resolution chain.
       Without this, textures uploaded mip by mip (or re-initialised later) come back. */
    if (t == GL_TEXTURE_2D && (p == GL_TEXTURE_BASE_LEVEL || p == TEX_MAX_LEVEL)) {
        GLuint id = tl_bound[tl_unit];
        if (id > 0 && id < MAXTEX && g_gr[id].load()) {
            int want = (int)g_grbase[id].load();
            if (v < want) {
                static std::atomic<int> once{0};
                if (once++ < 40) L("GRASSLOCK id=%u p=0x%x was=%d now=%d\n", id, (unsigned)p, v, want);
                v = want;
            }
        }
    }
    if (t == GL_TEXTURE_2D && (p == GL_TEXTURE_MIN_FILTER || p == GL_TEXTURE_MAG_FILTER)) {
        GLuint id = tl_bound[tl_unit];
        if (id > 0 && id < MAXTEX) {
            /* Scope/reticle atlas: never alter its filter regardless of active mode.
               Without this guard, flat mode forces GL_NEAREST on the scope texture
               (via g_tf[id]=1 set in tex_post) which is what causes scope blur. */
            if (!g_sp[id].load() && g_tf[id].load()) {
                if (tt > 0) {
                    /* True Pixelated: sharp texels, keep the full-resolution mip chain */
                    GLint mn, mg; tt_filters(mn, mg);
                    v = (p == GL_TEXTURE_MAG_FILTER) ? mg : mn;
                    g_forced++;
                } else if (fl > 0) {
                    /* Flat: NEAREST for both filters so the small mip stays a solid color */
                    v = GL_NEAREST;
                    g_forced++;
                } else if (st > 0) {
                    /* Detail Cut: only the magnification filter is changed */
                    if (p == GL_TEXTURE_MAG_FILTER) { v = GL_NEAREST; g_forced++; }
                } else {
                    v = GL_NEAREST;
                    g_forced++;
                }
            }
        }
    }
    if (auto f = orig_or(real_tp, "glTexParameteri", h_tp)) f(t, p, v);
}

static void (*o_tpf)(GLenum, GLenum, GLfloat) = nullptr;
static void h_tpf(GLenum t, GLenum p, GLfloat v) {
    if ((g_style.load() > 0 || g_flat.load() > 0 || g_testtex.load() > 0) && p == TEX_ANISO && v > 1.0f) v = 1.0f;
    if (auto f = orig_or(o_tpf, "glTexParameterf", h_tpf)) f(t, p, v);
}

static void (*o_smp)(GLuint, GLenum, GLint) = nullptr;
static void h_smp(GLuint s, GLenum p, GLint v) {
    g_smp++;
    if (auto f = orig_or(o_smp, "glSamplerParameteri", h_smp)) f(s, p, v);
}

/* ---------- Texture groups, skip rules, minimum size, start delay ---------- */
static inline int64_t now_ns();
static std::atomic<int> g_minsz{64};                 /* minsz.txt: textures smaller than this are left untouched */
static std::atomic<int> g_delay{0};                     /* delay.txt: seconds after launch during which no textures are modified */
static std::atomic<int64_t> g_tstart{0};
struct Sk { int fmt, a, b; int hit = 0; };   /* hit: set once the rule has matched a texture (logged as SKIPHIT) */
static std::vector<Sk> g_bloff;                      /* bltoff.txt: built-in skip rules disabled by the user; read once at startup */
static std::vector<Sk> g_skip;                       /* skip.txt: "fmt size" (size 0 = any) or "fmt w h"; read once at startup */
struct Grp { int fmt; int sz; int n; int ap; };
static const int MAXG = 96;
static Grp g_grp[MAXG];
static int g_ng = 0;
static std::mutex g_gm;
static std::atomic<int> g_gdirty{0};
static std::atomic<int> g_sk_delay{0}, g_sk_minsz{0}, g_sk_rule{0}, g_cand{0}, g_nobound{0};   /* why candidates were left untouched */

static thread_local bool tl_revisit = false;          /* true while a delayed texture is being processed (see revisit_pending) */
static void grp_note(int fmt, int sz, bool applied) {
    std::lock_guard<std::mutex> lk(g_gm);
    for (int i = 0; i < g_ng; i++)
        if (g_grp[i].fmt == fmt && g_grp[i].sz == sz) { if (!tl_revisit) g_grp[i].n++; if (applied) g_grp[i].ap++; g_gdirty = 1; return; }
    if (tl_revisit) return;
    if (g_ng < MAXG) { g_grp[g_ng].fmt = fmt; g_grp[g_ng].sz = sz; g_grp[g_ng].n = 1; g_grp[g_ng].ap = applied ? 1 : 0; g_ng++; g_gdirty = 1; }
}

/* Built-in skip rules, compiled in. Each one can be switched off through
   bltoff.txt (plain text, one rule per line).
   37497 256x512                  scope / reticle atlas (Lava Remix)
   37493, 37492, 37497 128x128    small character-detail textures */
/* How many entries in g_builtin are scope-atlas entries (must match the count below).
   tex_post uses this to mark g_sp[] so h_tp never alters the scope filter. */
static const int SCOPE_BUILTIN_N = 4;
static const Sk g_builtin[] = {
    /* Fix scope: scope frame and reticle (sizes change between sessions, so every size seen so far is listed).
       These are ALSO marked in g_sp[] by tex_post so the flat-mode filter path in h_tp cannot blur them. */
    {37497, 256, 512},
    {37497, 512, 1024},
    {37497, 512, 256},
    {37497, 512, 512},
    /* Fix menu: lobby and menu buttons */
    {37496, 512, 512},
    /* Fix operators / weapon skins / HUD: large square ASTC atlases used for character
       and weapon skin textures. These share the same ASTC formats as terrain but are
       2048×2048 (confirmed by blurry operator skin reports when is_op_skin threshold
       was 1024). The grass block already guards mx>=2048 as is_op_skin, but adding them
       here also prevents the look-mode (flat/testtex) from altering their filter.
       0x9279 = ASTC 4x4 LDR sRGB — most common operator/skin atlas format
       0x9275 = ASTC 6x6 LDR sRGB — alternative skin atlas
       0x93d0 = ASTC 4x4 KHR RGBA — high-quality skin/HUD atlas
       0x93d4 = ASTC 8x8 KHR RGBA — compressed skin atlas
       Weapon skin atlases are also at 1024×1024 for lower-LOD variants — these
       get partially processed by the look mode (the LOOK entries in the log) which
       is intentional (blocky weapons) unless you want them excluded too. */
    {0x9279, 2048, 2048},
    {0x9275, 2048, 2048},
    {0x93d0, 2048, 2048},
    {0x93d4, 2048, 2048},
    {0x9278, 2048, 2048},
    {0x9274, 2048, 2048},
};

static bool in_skip(int fmt, int w, int h) {
    int sz = std::max(w, h);
    for (auto &p : g_builtin) {
        if (p.fmt != fmt || p.a != w || p.b != h) continue;
        bool off = false;
        for (auto &o : g_bloff)
            if (o.fmt == p.fmt && o.a == p.a && o.b == p.b) { off = true; break; }
        if (!off) return true;
    }
    for (auto &p : g_skip) {
        if (p.fmt != 0 && p.fmt != fmt) continue;               /* v0.38: fmt 0 = any format */
        bool m = false;
        if (p.b == 0) m = (p.a == 0 || p.a == sz);
        else m = (p.a == w && p.b == h);
        if (m) {
            if (!p.hit) { p.hit = 1; L("SKIPHIT rule fmt=%d a=%d b=%d matched a texture fmt=%d %dx%d\n", p.fmt, p.a, p.b, fmt, w, h); }
            return true;
        }
    }
    return false;
}

/* TEXN: one log line per created texture, stamped with the wall-clock time.
   Comparing two logs makes it easy to pick out scopes and red-dot sights. */
static std::atomic<int> g_texn{0};
static void texn_log(int w, int h, int lv, int fmt, bool cand) {
    int n = ++g_texn;
    if (n > 6000) return;
    time_t tt = time(nullptr); struct tm tmv; localtime_r(&tt, &tmv);
    L("TEXN %02d:%02d:%02d t=%.1f %dx%d lv=%d fmt=0x%x cand=%d\n", tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
      (now_ns() - g_tstart.load()) / 1e9, w, h, lv, fmt, cand ? 1 : 0);
}

/* v0.38: textures created during the start delay are remembered and processed on the render thread once the
   delay is over (they used to be skipped for good, which is why delay=50 gave applied=0). */
struct Pend { GLuint id; GLsizei lv; GLenum fmt; GLsizei w, h; };
static std::vector<Pend> g_pend;
static size_t g_pend_i = 0;
static std::mutex g_pm;
static std::atomic<int> g_pend_n{0}, g_pend_drop{0}, g_revisited{0};
static std::atomic<int> g_n_ts3{0}, g_n_ts3_cmp{0}, g_n_cti2{0};   /* other texture upload paths (diagnostics) */
static void defer_add(GLuint id, GLsizei lv, GLenum fmt, GLsizei w, GLsizei h) {
    if (id == 0 || id >= MAXTEX) return;
    std::lock_guard<std::mutex> lk(g_pm);
    if (g_pend.size() >= 8192) { g_pend_drop++; return; }
    g_pend.push_back({id, lv, fmt, w, h});
    g_pend_n = (int)(g_pend.size() - g_pend_i);
}
static void defer_drop(GLuint id) {
    if (g_pend_n.load() == 0) return;
    std::lock_guard<std::mutex> lk(g_pm);
    for (size_t i = g_pend_i; i < g_pend.size(); i++) if (g_pend[i].id == id) { g_pend[i].id = 0; }
}

/* Scope atlases are the only textures that must survive No Grass unchanged.
   v0.44: 512x512 dropped from this list. The scope/menu atlases at that size are
   uploaded through glTexStorage2D and stay hard-protected through g_builtin/g_sp;
   the flat 512x512 ETC2 textures that only ever appear through glCompressedTexImage2D
   are streamed world chunks (the grass that v0.43 left behind). */
static bool is_scope_size(int w, int h) {
    return (w == 256 && h == 512) || (w == 512 && h == 1024) ||
           (w == 512 && h == 256);
}

/* Format + size rules used by both upload paths. Kept in one place so
   glTexStorage2D and glCompressedTexImage2D cannot disagree. */
static bool is_grass_texture(int gfmt, int w, int h) {
    int mx = std::max(w, h);
    bool rgb_etc2 = (gfmt == 37492 || gfmt == 37493) && mx <= 512;
    bool not_scope = !(gfmt == 37497 && is_scope_size(w, h));
    bool alpha_etc2 = (gfmt >= 37494 && gfmt <= 37497) && mx <= 512 && not_scope;
    /* v0.44b: RGBA ETC2 foliage keeps a full mip chain at 1024 (0x9278/0x9279 with
       lv=9 in the logs) and those are the dense grass fields. The plain-RGB ETC2
       formats at the same size are ground/terrain and stay untouched. Scope shapes
       (512x1024, 1024x512) are excluded. */
    bool foliage_1k = (gfmt == 37496 || gfmt == 37497) && w == 1024 && h == 1024;
    bool astc = (gfmt >= 0x93B0 && gfmt <= 0x93DD) && mx <= 1024;
    /* v0.44: PVRTC is deliberately NOT modified. Processed PVRTC caused broken texture
       reports on other GPUs, so those textures are left exactly as the game wrote them. */
    return rgb_etc2 || alpha_etc2 || foliage_1k || astc;
}

/* v0.44: streamed world chunks above 512 are single-mip (levels <= 1); UI, skin and
   scope atlases at the same format/size carry a full mip chain. Only the single-mip
   ones are treated as grass, so atlases keep their detail. */
static bool is_grass_texture_lv(int gfmt, int w, int h, int levels) {
    if (is_grass_texture(gfmt, w, h)) return true;
    bool etc2_any = (gfmt >= 37492 && gfmt <= 37497);
    int mx = std::max(w, h);
    if (etc2_any && mx == 1024 && levels >= 0 && levels <= 1) return true;
    return false;
}

/* Mark scope/menu/operator atlases before any look or grass rule sees them.
   soft=true is used by the direct-upload path, where fmt+size alone cannot tell a
   512x512 menu atlas from a 512x512 streamed world chunk. Such an ID is only
   protected if it was also seen through glTexStorage2D. */
static void mark_protected_texture(GLenum fmt, GLsizei w, GLsizei h, GLsizei lv, bool soft) {
    GLuint id = tl_bound[tl_unit];
    if (id == 0 || id >= MAXTEX) return;
    /* 37496/37497 512x512 is ambiguous: the lobby button atlas and the scope reticle
       atlas at that size carry a full mip chain (lv=8 in the logs), while the streamed
       world chunks that still show grass are single-mip (lv=1). Only the mip-chained
       ones are hard-protected; single-mip ones are left grass-eligible. */
    bool ambiguous = (w == 512 && h == 512 &&
                      ((int)fmt == 37496 || (int)fmt == 37497));
    for (const Sk &sk : g_builtin) {
        if (sk.fmt == (int)fmt && sk.a == (int)w && sk.b == (int)h) {
            g_sp[id] = 1;
            g_sp_soft[id] = (soft || (ambiguous && lv <= 1)) ? 1 : 0;
            return;
        }
    }
}

/* Push a grass texture past its last valid mip. lv is the number of mip levels for
   glTexStorage2D and the current uploaded level for glCompressedTexImage2D. */
static bool collapse_grass_texture(GLenum fmt, GLsizei w, GLsizei h, GLsizei lv, bool count_hit) {
    GLuint id = tl_bound[tl_unit];
    if (id == 0 || id >= MAXTEX) return false;
    if (g_sp[id].load() && !g_sp_soft[id].load()) {
        if (count_hit) texlog("SCOPE-SKIP", (int)fmt, w, h, lv);
        return false;
    }
    /* v0.49: tag only. Pushing a single-mip texture past its last level makes GLES
       sample an incomplete texture, which draws solid black on this device. Tagging
       leaves the pixels untouched so foliage that survives the draw rules still looks
       normal; the draw-skip rules do the actual grass removal. */
    if (g_grcol.load() <= 0) {
        g_gr[id] = 1;
        if (count_hit) {
            texlog("GRASSTAG", (int)fmt, w, h, lv);
            int n = ++g_applied;
            if (n <= 100 || n % 500 == 0)
                L("GRASSTAG #%d %dx%d lv=%d fmt=0x%x\n", n, w, h, lv, fmt);
        }
        return true;
    }
    auto tp = orig_or(real_tp, "glTexParameteri", h_tp);
    if (!tp) {
        static std::atomic<int> once{0};
        if (once++ < 5) L("GRASS skipped: glTexParameteri is unavailable\n");
        return false;
    }
    int base = (int)lv + 1;
    if (base < 1) base = 1;
    tp(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, base);
    tp(GL_TEXTURE_2D, TEX_MAX_LEVEL, base);
    g_grbase[id] = (uint8_t)(base > 255 ? 255 : base);
    g_gr[id] = 1;
    if (count_hit) {
        texlog("GRASS", (int)fmt, w, h, lv);
        int n = ++g_applied;
        if (n <= 100 || n % 500 == 0)
            L("GRASS #%d %dx%d lv=%d fmt=0x%x base=%d\n", n, w, h, lv, fmt, base);
    }
    return true;
}

/* v0.45b: the 2048x2048 ETC2 RGBA atlases carry the tuft cards but sit on the built-in
   skip list, so no grass rule ever reaches them. v25 removed the grass by coarsening
   every texture by two mip levels; this option does the same to just that atlas.
   gd2k.txt: 0 = leave alone | 1 = start sampling at mip 2 (v25 behaviour) | 2 = collapse
   to the last mip and pin it, like the small grass tiles. */
static bool grass_2k(GLenum fmt, GLsizei w, GLsizei h, GLsizei lv, bool count_hit) {
    int m = g_gd2k.load();
    if (m <= 0) return false;
    int f = (int)fmt;
    if (!((f == 37496 || f == 37497) && (int)w == 2048 && (int)h == 2048)) return false;
    GLuint id = tl_bound[tl_unit];
    if (id == 0 || id >= MAXTEX) return false;
    auto tp = orig_or(real_tp, "glTexParameteri", h_tp);
    if (!tp) return false;
    int base = 2;
    if (m >= 2) base = (int)lv + 1;
    else if (lv > 0 && base > (int)lv - 1) base = (int)lv - 1;
    if (base < 0) base = 0;
    tp(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, base);
    if (m >= 2) {
        tp(GL_TEXTURE_2D, TEX_MAX_LEVEL, base);
        g_gr[id] = 1;
        g_grbase[id] = (uint8_t)(base > 255 ? 255 : base);
    }
    if (count_hit) {
        texlog("GRASS2K", (int)fmt, w, h, lv);
        int n = ++g_applied;
        if (n <= 100 || n % 200 == 0)
            L("GRASS2K #%d id=%u %dx%d lv=%d fmt=0x%x base=%d mode=%d\n", n, id, w, h, lv, fmt, base, m);
    }
    return true;
}

/* v0.45c: the foliage cards are single-mip ETC2 RGBA tiles (lv=1 in the logs), so no
   base/max-level trick has anything to sample. Replace the uploaded compressed blocks
   with zeros instead: EAC alpha zero makes every texel fully transparent, so the
   alpha test drops the cards. Only small RGBA tiles are affected; terrain and skins
   stay untouched. */
static uint8_t g_zeros[512 * 512];

static GLuint dz_id(void) {
    GLuint id = tl_bound[tl_unit];
    return (id > 0 && id < MAXTEX) ? id : 0;
}

static bool dz_want(GLenum f, GLsizei w, GLsizei h, GLint l, GLsizei n, GLuint id) {
    if (!g_dz.load() || l != 0) return false;
    int ff = (int)f;
    if (ff != 37496 && ff != 37497) return false;
    if (id && g_sp[id].load()) return false;
    int tw = (id && g_mtw[id].load()) ? (int)g_mtw[id].load() : (int)w;
    int th = (id && g_mth[id].load()) ? (int)g_mth[id].load() : (int)h;
    int mx = std::max(tw, th);
    if (mx > g_dzmax.load()) return false;
    if ((size_t)n > sizeof g_zeros) return false;
    return true;
}

static void dz_note(GLuint id, GLenum f, GLsizei w, GLsizei h, const char *fn) {
    static std::atomic<int> once{0};
    int k = ++once;
    if (k <= 200) L("ZERO %s id=%u %dx%d fmt=0x%x\n", fn, id, (int)w, (int)h, f);
}

/* glCompressedTexImage2D path. Unity uses this for PVRTC and on GLES2 fallbacks;
   without it those textures never reached tex_post at all. */static void tex_direct(GLenum t, GLsizei l, GLenum fmt, GLsizei w, GLsizei h) {
    if (t != GL_TEXTURE_2D || l < 0 || !g_nogrss.load()) return;
    mark_protected_texture(fmt, w, h, l, true);
    if (grass_2k(fmt, w, h, l, l == 0)) return;
    if (!is_grass_texture((int)fmt, (int)w, (int)h)) {
        if (l == 0 && (is_cmp(fmt) || ((int)fmt >= 0x8C00 && (int)fmt <= 0x8C03)))
            texlog("NOGRSS-PASS", (int)fmt, w, h, l + 1);
        return;
    }
    GLuint id = tl_bound[tl_unit];
    if (id == 0 || id >= MAXTEX || g_stored[id].load()) return;
    if (l == 0 && w == 512 && h == 512 && ((int)fmt == 37496 || (int)fmt == 37497))
        L("T512 id=%u fmt=0x%x soft=%d\n", id, (unsigned)fmt, (int)g_sp_soft[id].load());
    collapse_grass_texture(fmt, w, h, l, l == 0);
}

static void tex_post(GLenum t, GLsizei lv, GLenum fmt, GLsizei w, GLsizei h, bool revisit);
static void (*o_st)(GLenum, GLsizei, GLenum, GLsizei, GLsizei) = nullptr;
static void h_st(GLenum t, GLsizei lv, GLenum fmt, GLsizei w, GLsizei h) {
    if (auto f = orig_or(o_st, "glTexStorage2D", h_st)) f(t, lv, fmt, w, h);
    GLuint id = tl_bound[tl_unit];
    if (id > 0 && id < MAXTEX) { g_stored[id] = 1; tmeta_set(id, w, h, fmt, lv); }
    tex_post(t, lv, fmt, w, h, false);
}
static void tex_post(GLenum t, GLsizei lv, GLenum fmt, GLsizei w, GLsizei h, bool revisit) {
    /* v0.52: Unity now drives filtering through sampler objects, so it may never call
       glTexParameteri itself. LSPlt then leaves real_tp null and every look mode (Flat,
       True Pixelated, Detail Cut, Pixel Blocks) silently did nothing. Resolve it here instead
       of waiting for a call the game does not make. */
    if (!real_tp) {
        (void)orig_or(real_tp, "glTexParameteri", h_tp);
        static std::atomic<int> once{0};
        if (!once.exchange(1)) L("TPFIX real_tp=%p (look modes were waiting for glTexParameteri)\n", (void *)real_tp);
    }
    int b = g_bias.load(), k = g_blk.load();
    int mx = std::max(w, h);
    bool cand = (t == GL_TEXTURE_2D && lv >= 3 && mx >= 64 && is_cmp(fmt));
    if (!revisit && t == GL_TEXTURE_2D && mx >= 16) texn_log((int)w, (int)h, (int)lv, (int)fmt, cand);

    /* Mark protected textures before any rule runs. This must not depend on lv>=3:
       scope/texture atlases can be uploaded as a single mip. */
    if (t == GL_TEXTURE_2D && mx >= 16) mark_protected_texture(fmt, w, h, lv, false);

    /* Grass/foliage removal: BEFORE the look-candidate gate and skip rules.
       A 64px single-mip grass tile has lv==1 and used to return at `if (!cand)`.
       Formats covered: ETC2 RGB/RGBA, ASTC, and PVRTC (box loot path). */
    if (g_nogrss.load() && t == GL_TEXTURE_2D && mx >= 16) {
        if (grass_2k(fmt, w, h, lv, true)) return;
        if (is_grass_texture_lv((int)fmt, (int)w, (int)h, (int)lv)) {
            bool acted = collapse_grass_texture(fmt, w, h, lv, true);
            /* v0.52: tag-only mode (grcol=0) changes no texture state, so the texture can
               continue into the look modes. Returning here made Flat / True Pixelated do
               nothing on every ETC2 world texture as soon as No Grass was enabled. */
            if (acted && g_grcol.load() > 0) return;
        }
        /* Only log formats that could plausibly carry a compressed foliage texture. */
        if (is_cmp(fmt) || ((int)fmt >= 0x8C00 && (int)fmt <= 0x8C03))
            texlog("NOGRSS-PASS", (int)fmt, w, h, lv);
    }

    /* Smoke/particle reduction: BEFORE skip check for the same reason.
       fmt 37494/37495 = punchthrough alpha ETC2, fmt 37496 = full RGBA8 ETC2 EAC (smoke sheets).
       Size cap <=256 avoids menu button surface (37496 512x512).
       After collapsing to last mip, we also apply the active look-mode filter so smoke
       visually matches the rest of the scene across every mode:
         flat        → GL_NEAREST / GL_NEAREST  (solid pixel block)
         true pixel  → tt_filters()              (sharp pixelated, respects smooth toggle)
         detail cut  → GL_NEAREST on MAG only    (sharp edges, keeps mip chain)
         near        → GL_NEAREST_MIPMAP_NEAREST (crisp mip, no blur)
       No look mode active → no filter change (smoke just collapses to tiny mip). */
    /* v0.52c: with No Grass on, the collapse is deferred to smoke_apply_if_neutral so the
       grass/foliage cards that share these formats cannot be turned into black blobs. */
    if (g_nosmk.load() && !g_nogrss.load()) {
        bool is_smoke = ((int)fmt == 37496 || (int)fmt == 37494 || (int)fmt == 37495)
                        && mx >= 64 && mx <= 256;
        if (is_smoke) {
            GLuint id = tl_bound[tl_unit];
            auto tp = orig_or(real_tp, "glTexParameteri", h_tp);
            if (id > 0 && id < MAXTEX && tp) {
                int base = (int)lv - 1;
                if (base < 0) base = 0;
                tp(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, base);
                tp(GL_TEXTURE_2D, TEX_MAX_LEVEL, base);
                /* Apply look-mode filter so collapsed smoke matches the scene visually.
                   True Pixelated (tt>0) is intentionally excluded: forcing NEAREST on a
                   1-2px mip produces a solid opaque block identical to Flat mode — worse
                   than the original smoke. Collapsing the mip alone already makes smoke
                   near-invisible; no filter change needed. */
                int tt = g_testtex.load();
                int fl = g_flat.load();
                int sty = g_style.load();
                int nr = g_near.load();
                if (tt > 0) {
                    /* intentionally skip filter override — mip collapse is enough */
                } else if (fl > 0) {
                    tp(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                    tp(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                    g_tf[id] = 1;
                } else if (sty > 0 && g_sedge.load()) {
                    tp(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                    g_tf[id] = 1;
                } else if (nr > 0) {
                    tp(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
                    tp(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                    g_tf[id] = 1;
                }
                texlog("SMOKE", (int)fmt, w, h, lv);
                int n = ++g_applied;
                if (n <= 100 || n % 500 == 0)
                    L("SMOKE #%d %dx%d lv=%d fmt=0x%x base=%d tt=%d fl=%d sty=%d nr=%d\n",
                      n, w, h, lv, fmt, base, tt, fl, sty, nr);
            }
            return;
        }
    }

    /* Look modes need a real mip chain. Grass and smoke ran above, before this gate. */
    if (!cand) return;
    if (!revisit) g_cand++;

    bool skip = false;
    if (in_skip((int)fmt, (int)w, (int)h)) { skip = true; if (!revisit) g_sk_rule++; texlog("SKIP-RULE", (int)fmt, w, h, lv); }
    else if (mx < g_minsz.load()) { skip = true; if (!revisit) g_sk_minsz++; texlog("SKIP-MINSZ", (int)fmt, w, h, lv); }
    else {
        GLuint id2 = tl_bound[tl_unit];
        if (id2 > 0 && id2 < MAXTEX && g_sp[id2])
            texlog("SCOPE-LOOK", (int)fmt, w, h, lv);  /* scope texture reaching look modes — should not change filter */
        else {
            texlog("LOOK", (int)fmt, w, h, lv);         /* regular texture entering look mode path */
            /* UI-CAND: same as LOOK but only when no look mode is active — these are
               textures the module would process if a mode were on, useful for identifying
               HUD/menu/settings/navigation UI textures that get scrambled under flat/testtex.
               Navigate to the main menu, lobby, settings, HUD editor with nogrss=1 and all
               look modes OFF, then collect tex_seen.log — UI-CAND entries are your targets. */
            if (!g_flat.load() && !g_testtex.load() && !g_style.load() && !g_near.load() && !g_blk.load())
                texlog("UI-CAND", (int)fmt, w, h, lv);
        }
    }

    int dl = g_delay.load();
    if (!skip && !revisit && dl > 0 && now_ns() - g_tstart.load() < (int64_t)dl * 1000000000LL) {
        skip = true; g_sk_delay++;
        defer_add(tl_bound[tl_unit], lv, fmt, w, h);       /* v0.38: come back to it after the delay */
    }
    if (!skip && !revisit && tl_bound[tl_unit] == 0) g_nobound++;

    /* Test Tex: force NEAREST sampling only — full texture data, sharp pixel look. */
    int tt = g_testtex.load();
    if (tt > 0) {
        grp_note((int)fmt, mx, !skip);
        if (!skip && real_tp) {
            GLuint id = tl_bound[tl_unit];
            if (id > 0 && id < MAXTEX) {
                g_tf[id] = 1; g_flagged++;
                GLint mn, mg; tt_filters(mn, mg);
                real_tp(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mn);
                real_tp(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mg);
                int sz = g_ttsize.load();
                if (sz == -1) {
                    /* Fine: never sample coarser than mip 3, so distant surfaces stay finer than Normal with less shimmer than Finer */
                    int cap = (int)lv - 1;
                    if (cap > 3) cap = 3;
                    if (cap < 0) cap = 0;
                    real_tp(GL_TEXTURE_2D, TEX_MAX_LEVEL, cap);
                } else if (sz > 0) {
                    /* bigger pixels: start from a coarser mip, keep at least 8 px */
                    int base = sz;
                    while (base > 0 && (mx >> base) < 8) base--;
                    if (base > (int)lv - 1) base = (int)lv - 1;
                    if (base > 0) real_tp(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, base);
                }
                if (g_lowq.load() && lv > 2) {
                    int qbase = (sz > 0 ? sz : 1);
                    if (qbase < 1) qbase = 1;
                    if (qbase > (int)lv - 1) qbase = (int)lv - 1;
                    real_tp(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, qbase);
                }
            }
            int n = ++g_applied;
            if (n <= 100 || n % 500 == 0)
                L("TESTTEX #%d %dx%d lv=%d fmt=0x%x size=%d smooth=%d\n", n, w, h, lv, fmt, g_ttsize.load(), g_ttsm.load());
        }
        return;
    }

    /* v19 Flat Color: lock to tiny mips so the surface is near-solid color (lighting still applies). */
    int fl = g_flat.load();
    if (fl > 0) {
        /* v1.2: big atlases (buildings, lobby backdrop, weapon skins) are no longer left
           detailed above 512 px, which is what made houses render normally after v0.56.
           They now collapse to a coarse mip (not 1x1), so walls go flat while the atlas
           colour layout survives and nothing turns black.
           flatmin/flatmax/flattgt are hidden knobs; v2 defaults 1024 / 0 / 128 so
           the 1024px operator LODs keep detail and enemies stay visible at range. */
        int fmin = g_flatmin.load(), fmax = g_flatmax.load();
        bool bigatlas = mx > 512 && fmin > 0 && mx >= fmin && (fmax <= 0 || mx <= fmax) && mx < 2048;
        if (mx > 512 && !bigatlas) {
            static std::atomic<int> fs{0};
            int n = ++fs;
            if (n <= 20) L("FLATBIG %dx%d lv=%d fmt=0x%x left detailed (flatsafe min=%d max=%d)\n", w, h, lv, fmt, fmin, fmax);
            return;
        }
        /* strength 1..4 → target remaining size ~8, 4, 2, 1 px */
        static const int FTGT[] = {0, 8, 4, 2, 1};
        int tgt = g_lowq.load() ? 1 : FTGT[fl < 4 ? fl : 4];
        if (bigatlas) {
            int ft = g_flattgt.load();
            if (ft > 0) tgt = ft;
            if (tgt > 256) tgt = 256;
        }
        int base = 0;
        if (!skip && mx > tgt)
            while ((mx >> (base + 1)) >= tgt && base < (int)lv - 1) base++;
        grp_note((int)fmt, mx, base > 0);
        if (base > 0 && real_tp) {
            GLuint id = tl_bound[tl_unit];
            /* v1.2: while the home lobby is on screen, only arm the texture. The mip lock
               is applied on its first in-match draw (flat_late_apply), so lobby art is
               never flattened: the Verdansk backdrop, operator and menu keep full detail. */
            if (g_flatgate.load() && !g_inmatch.load() && id > 0 && id < MAXTEX) {
                g_fbase[id].store((uint8_t)base);
                if (!g_fpend[id].exchange(1)) g_fpendn.fetch_add(1);
                static std::atomic<int> fh{0};
                int n = ++fh;
                if (n <= 40)
                    L("FLATHOLD #%d %dx%d lv=%d fmt=0x%x base=%d tgt=%d id=%u\n", n, w, h, lv, fmt, base, tgt, id);
                return;
            }
            real_tp(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, base);
            real_tp(GL_TEXTURE_2D, TEX_MAX_LEVEL, base);   /* lock: no higher mips */
            if (id > 0 && id < MAXTEX) {
                g_tf[id] = 1; g_flagged++;
                real_tp(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                real_tp(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            }
            int n = ++g_applied;
            if (n <= 100 || n % 500 == 0)
                L("FLAT #%d %dx%d lv=%d fmt=0x%x base=%d tgt=%d\n", n, w, h, lv, fmt, base, tgt);
        }
        return;
    }

    int sty = g_style.load();
    if (sty > 0) {
        /* Detail Cut: raise min LOD only; original filters kept except optional sharp MAG */
        int lod = skip ? 0 : std::min(sty + (g_lowq.load() ? 1 : 0), (int)lv - 2);
        grp_note((int)fmt, mx, lod > 0);
        if (lod > 0 && real_tp) {
            real_tp(GL_TEXTURE_2D, TEX_MIN_LOD, lod);
            if (g_sedge.load()) {
                GLuint id = tl_bound[tl_unit];
                if (id > 0 && id < MAXTEX) {
                    g_tf[id] = 1; g_flagged++;
                    real_tp(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                }
            }
            int n = ++g_applied;
            if (n <= 100 || n % 500 == 0)
                L("STYLE #%d %dx%d lv=%d fmt=0x%x lod=%d edge=%d\n", n, w, h, lv, fmt, lod, g_sedge.load());
        }
        return;
    }
    int base = 0;
    if (!skip) {
        if (k > 0) {
            if (mx > k)
                while ((mx >> (base + 1)) >= k && base < (int)lv - 2) base++;
        } else if (b > 0 && lv >= 4 && mx >= 512) {
            base = std::min(b, (int)lv - 2);
        }
        if (g_lowq.load() && lv >= 3 && base < 1) base = 1;
    }
    grp_note((int)fmt, mx, base > 0);
    if (base > 0 && real_tp) {
        real_tp(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, base);
        if (g_near.load()) {
            GLuint id = tl_bound[tl_unit];
            if (id > 0 && id < MAXTEX) {
                g_tf[id] = 1; g_flagged++;
                real_tp(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                real_tp(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            }
        }
        int n = ++g_applied;
        if (n <= 100 || n % 500 == 0)
            L("APPLIED #%d %dx%d lv=%d fmt=0x%x base=%d blk=%d\n", n, w, h, lv, fmt, base, k);
    }
}

/* Render thread, once per frame: process textures that were created during the start delay. */
static void revisit_pending() {
    if (g_pend_n.load() == 0) return;
    int dl = g_delay.load();
    if (dl > 0 && now_ns() - g_tstart.load() < (int64_t)dl * 1000000000LL) return;
    Pend batch[48]; int nb = 0;
    {
        std::lock_guard<std::mutex> lk(g_pm);
        while (nb < 48 && g_pend_i < g_pend.size()) { Pend p = g_pend[g_pend_i++]; if (p.id) batch[nb++] = p; }
        if (g_pend_i >= g_pend.size()) { g_pend.clear(); g_pend_i = 0; g_pend_n = 0; }
        else g_pend_n = (int)(g_pend.size() - g_pend_i);
    }
    if (!nb) return;
    typedef GLboolean (*is_t)(GLuint);
    typedef void (*giv_t)(GLenum, GLint *);
    static is_t is_tex = (is_t)real_sym("glIsTexture");
    static giv_t giv = (giv_t)real_sym("glGetIntegerv");
    auto bindf = orig_or(o_bind, "glBindTexture", h_bind);
    if (!is_tex || !giv || !bindf || !real_tp) { static int w = 0; if (!w++) L("REVISIT unavailable (is=%d giv=%d bind=%d tp=%d)\n", is_tex != nullptr, giv != nullptr, bindf != nullptr, real_tp != nullptr); return; }
    GLint prev = 0; giv(0x8069 /* GL_TEXTURE_BINDING_2D */, &prev);
    GLuint prev_tl = tl_bound[tl_unit];
    int done = 0;
    for (int i = 0; i < nb; i++) {
        if (!is_tex(batch[i].id)) continue;
        bindf(GL_TEXTURE_2D, batch[i].id);
        tl_bound[tl_unit] = batch[i].id;
        tl_revisit = true;
        tex_post(GL_TEXTURE_2D, batch[i].lv, batch[i].fmt, batch[i].w, batch[i].h, true);
        tl_revisit = false;
        done++;
    }
    bindf(GL_TEXTURE_2D, (GLuint)prev);
    tl_bound[tl_unit] = prev_tl;
    int tot = (g_revisited += done);
    static int logged = 0;
    if (logged++ < 10) L("REVISIT batch=%d done=%d total=%d pending=%d applied=%d\n", nb, done, tot, g_pend_n.load(), g_applied.load());
}

/* Plain-words reason why nothing was changed yet; "none" once at least one texture was applied. */
static std::string why0_reason() {
    if (g_applied.load() > 0) return "none";
    std::string r;
    auto add = [&](const std::string &x) { if (!r.empty()) r += ","; r += x; };
    if (g_hook_state.load() != 1) add("hook_not_active");
    if (!g_near.load() && !g_style.load() && !g_flat.load() && !g_testtex.load()) add("look_off");
    if (g_cand.load() == 0) add("no_candidates");
    if (g_sk_delay.load() > 0) add("delay(" + std::to_string(g_sk_delay.load()) + ")");
    if (g_sk_minsz.load() > 0) add("minsz(" + std::to_string(g_sk_minsz.load()) + ")");
    if (g_sk_rule.load() > 0) add("skip_rule(" + std::to_string(g_sk_rule.load()) + ")");
    if (g_nobound.load() > 0) add("unbound(" + std::to_string(g_nobound.load()) + ")");
    return r.empty() ? "unknown" : r;
}

static void grp_dump(double t_s) {
    st_seti("cand", g_cand.load()); st_seti("applied", g_applied.load());
    st_seti("skip_rule", g_sk_rule.load()); st_seti("skip_minsz", g_sk_minsz.load());
    st_seti("skip_delay", g_sk_delay.load()); st_seti("revisited", g_revisited.load()); st_seti("ts3_cmp", g_n_ts3_cmp.load()); st_set("why0", why0_reason());
    st_seti("draws", g_draws.load()); st_seti("dskip", g_dskip.load());
    L("TEXSKIP applied=%d cand=%d skip_rule=%d skip_minsz=%d skip_delay=%d unbound=%d revisited=%d pending=%d dropped=%d ts3=%d ts3cmp=%d cti2=%d draws=%d dskip=%d gdraw=%d gdmin=%d gdcnt=%d gdsz=%d gd2k=%d dz=%d dzmax=%d census=%d kill=%d gk=%d gkhit=%d kw=%d kwhit=%d sig=%d sighit=%d gtexthr=%d texhit=%d dgreen=%d dgn=%d dswap=%d fhit=%d fmiss=%d fmain=%d fprep=%d pskip=%d pskiphit=%d\n", g_applied.load(), g_cand.load(), g_sk_rule.load(), g_sk_minsz.load(), g_sk_delay.load(), g_nobound.load(), g_revisited.load(), g_pend_n.load(), g_pend_drop.load(), g_n_ts3.load(), g_n_ts3_cmp.load(), g_n_cti2.load(), g_draws.load(), g_dskip.load(), g_gdraw.load(), g_gdmin.load(), g_gdcnt.load(), g_gdsz.load(), g_gd2k.load(), g_dz.load(), g_dzmax.load(), g_census.load(), g_khit.load(), g_gk.load(), g_gkhit.load(), g_curprog_grass.load(), g_kwhit.load(), g_gksig.load(), g_sighit.load(), g_gtexthr.load(), g_texhit.load(), g_dgreen.load(), g_dgn_tex.load(), g_dgn_swap.load(), g_fhit.load(), g_fmiss.load(), g_fmain.load(), g_fprep.load(), g_pskip.load(), g_pskiphit.load());
    Grp tmp[MAXG]; int n;
    { std::lock_guard<std::mutex> lk(g_gm); n = g_ng; for (int i = 0; i < n; i++) tmp[i] = g_grp[i]; g_gdirty = 0; }
    for (int i = 0; i < n; i++)
        L("TEXG t=%.0f fmt=%d hex=0x%x sz=%d n=%d ap=%d\n", t_s, tmp[i].fmt, tmp[i].fmt, tmp[i].sz, tmp[i].n, tmp[i].ap);
}

/* ---------- Frame-time logger and FPS cap ---------- */
static std::atomic<int> g_fps{0};          /* 0 = no cap (logging only) */
static std::atomic<pid_t> g_rt{0};         /* render thread (first thread to call eglSwapBuffers) */

static inline int64_t now_ns() {
    timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* ---------- Freeze logger (diagnostics only, no effect on gameplay) ---------- */
/* fz.txt: 0 = off (no extra hooks installed), 1 = on (default) */
static std::atomic<int> g_fz{1};
static std::atomic<int64_t> g_t0{0};       /* time of the first rendered frame; log timestamps are relative to it */

enum { K_COMP, K_LINK, K_PBIN, K_BUF, K_TEX, K_N };
static std::atomic<int> c_cnt[2][K_N];     /* [0] = render thread, [1] = all other threads */
static std::atomic<int64_t> c_ns[2][K_N];

static thread_local pid_t tl_tid = 0;
static inline bool on_rt() {
    if (!tl_tid) tl_tid = (pid_t)syscall(SYS_gettid);
    return tl_tid == g_rt.load();
}

#define TIMED(K, call) do { \
    int64_t t0_ = now_ns(); call; int64_t d_ = now_ns() - t0_; \
    int i_ = on_rt() ? 0 : 1; c_cnt[i_][K]++; c_ns[i_][K] += d_; } while (0)

static void prog_introspect(GLuint p);
static bool prog_is_grass(GLuint p);
static void tiny_add(GLuint prog, GLuint tex, GLsizei count, GLsizei inst);
static bool tiny_should_skip(GLuint prog, GLsizei count);
static void tiny_dump(void);
static void kw_reload(void);
static void sig_reload(void);

static void (*o_comp)(GLuint) = nullptr;
static void h_comp(GLuint s) { auto fn_ = orig_or(o_comp, "glCompileShader", h_comp); if (!fn_) return; TIMED(K_COMP, fn_(s)); }

static void (*o_link)(GLuint) = nullptr;
static void h_link(GLuint p) {
    auto fn_ = orig_or(o_link, "glLinkProgram", h_link); if (!fn_) return;
    TIMED(K_LINK, fn_(p));
    if (g_nogrss.load()) prog_introspect(p);
}

static void (*o_pbin)(GLuint, GLenum, const void *, GLsizei) = nullptr;
static void h_pbin(GLuint p, GLenum f, const void *b, GLsizei n) {
    auto fn_ = orig_or(o_pbin, "glProgramBinary", h_pbin); if (!fn_) return;
    TIMED(K_PBIN, fn_(p, f, b, n));
    if (g_nogrss.load()) prog_introspect(p);
}

static void (*o_buf)(GLenum, GLsizeiptr, const void *, GLenum) = nullptr;
static void h_buf(GLenum t, GLsizeiptr sz, const void *d, GLenum u) {
    auto fn_ = orig_or(o_buf, "glBufferData", h_buf); if (!fn_) return; TIMED(K_BUF, fn_(t, sz, d, u));
}

/* Textures that never reach the compressed paths (plain glTexImage2D uploads) are
   invisible to the grass rules. Log them once per (internal format, size) so we can
   see whether the surviving foliage is one of them. */
struct RawKey { int f, w, h; };
static RawKey g_rawk[64];
static int g_rawn = 0;
static std::mutex g_rawm;
static void raw_note(int f, int w, int h) {
    std::lock_guard<std::mutex> lk(g_rawm);
    for (int i = 0; i < g_rawn; i++)
        if (g_rawk[i].f == f && g_rawk[i].w == w && g_rawk[i].h == h) return;
    if (g_rawn < 64) {
        g_rawk[g_rawn].f = f; g_rawk[g_rawn].w = w; g_rawk[g_rawn].h = h; g_rawn++;
        L("RAW fmt=0x%x %dx%d\n", f, w, h);
    }
}

/* ---------- v0.51: terrain de-green ----------
   The last grass at Farm is painted by the landscape shader from its splat textures, so there is
   no draw call left to drop. Texture data must never be rewritten here (a bad mip renders solid
   black on this GPU), so a green ETC2 texture used by a landscape program is swapped, for that one
   draw only, with a procedural dirt tile. PVRTC never reaches this code. */
static bool etc2_avg(const unsigned char *p, size_t bytes, GLenum fmt, int w, int h, int *ar, int *ag, int *ab) {
    int stride = 8, off = 0;
    if (fmt == 0x9278 || fmt == 0x9279) { stride = 16; off = 8; }        /* ETC2 RGBA8 EAC: alpha block first */
    else if (fmt >= 0x9274 && fmt <= 0x9277) { stride = 8; off = 0; }    /* ETC2 RGB8 / punchthrough */
    else return false;
    long bw = (w + 3) / 4, bh = (h + 3) / 4;
    long nb = bw * bh;
    if (nb <= 0 || (size_t)(nb * stride) > bytes) return false;
    long step = nb / 256; if (step < 1) step = 1;
    long sr = 0, sg = 0, sb = 0; int n = 0;
    for (long i = 0; i < nb; i += step) {
        const unsigned char *q = p + (size_t)i * stride + off;
        unsigned b7 = q[7], b6 = q[6], b5 = q[5];
        unsigned m5 = b7 >> 3;                       /* ETC2-specific modes use bits 63..59 all zero/one */
        if (m5 == 0 || m5 == 31) continue;
        sr += (long)(b7 >> 4) * 17; sg += (long)(b6 >> 4) * 17; sb += (long)(b5 >> 4) * 17;
        n++;
    }
    if (n < 8) return false;
    *ar = (int)(sr / n); *ag = (int)(sg / n); *ab = (int)(sb / n);
    return true;
}

/* v0.52c: No Smoke used to collapse every 64-256 px ETC2 RGBA card at glTexStorage2D
   time, before any pixel was known. The grass/foliage cards share those formats and
   sizes, and the 1x1 mip of a mostly transparent green card averages to near black, so
   every tuft and bush rendered as a black silhouette. With No Grass on, the collapse is
   now deferred until the level-0 pixels show a neutral grey/white sheet; green cards are
   left for the field rule. */
static void smoke_apply_if_neutral(GLuint id, int fmt, int w, int h, int r, int g, int b) {
    /* v0.53: No Smoke stays completely out of the way while No Grass is on. Even a
       "neutral" card (dry olive grass) collapsed to its 1x1 mip reads as a black blob. */
    if (g_nogrss.load()) return;
    if (!g_nosmk.load()) return;
    if (!(fmt == 37494 || fmt == 37495 || fmt == 37496)) return;
    int mx = std::max(w, h);
    if (mx < 64 || mx > 256) return;
    if (g_smoked[id].load()) return;
    if (g >= 32 && g > r + 6 && g > b + 10) return;     /* green card: not smoke */
    auto tp = orig_or(real_tp, "glTexParameteri", h_tp);
    if (!tp) return;
    int lv = (int)g_mtlv[id].load();
    int base = lv > 0 ? lv - 1 : 0;
    tp(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, base);
    tp(GL_TEXTURE_2D, TEX_MAX_LEVEL, base);
    g_smoked[id] = 1;
    texlog("SMOKE", fmt, w, h, lv);
    int c = ++g_applied;
    if (c <= 100 || c % 500 == 0)
        L("SMOKE #%d id=%u %dx%d lv=%d fmt=0x%x base=%d avg=%d,%d,%d\n",
          c, id, w, h, lv, fmt, base, r, g, b);
}

static void dgreen_probe(GLenum fmt, GLsizei w, GLsizei h, GLsizei n, const void *p) {
    /* The green flags feed both the landscape swap (dgreen) and the v0.52 field rule, so
       turning dgreen off must not blind it. The smoke deferral also needs the pixels. */
    if ((!g_nogrss.load() && !g_nosmk.load()) || !p || w <= 0 || h <= 0) return;
    if (std::max((int)w, (int)h) < 64) return;     /* v0.52: the field cards are 64-256 px */
    int r, g, b;
    if (!etc2_avg((const unsigned char *)p, (size_t)(n > 0 ? n : 0), fmt, w, h, &r, &g, &b)) return;
    GLuint id = tl_bound[tl_unit];
    if (id == 0 || id >= MAXTEX) return;
    g_avg[id] = (uint32_t)((r << 16) | (g << 8) | b);
    smoke_apply_if_neutral(id, (int)fmt, (int)w, (int)h, r, g, b);
    if (!g_nogrss.load()) return;
    int tw = (int)g_mtw[id].load(), th = (int)g_mth[id].load();
    bool full = (tw <= 0 || th <= 0) || ((int)w >= tw && (int)h >= th);
    if (!(g >= 32 && g > r + 6 && g > b + 10)) {     /* green must clearly dominate */
        /* v0.52: a pooled texture id can be refilled with different content. A full
           re-upload that is no longer green must drop the old flag, or the field rule
           would keep blanking a texture that changed between matches. */
        if (full) g_green[id] = 0;
        return;
    }
    g_green[id] = 1;
    int c = ++g_dgn_tex;
    if (c <= 80) L("DGREEN #%d id=%u %dx%d fmt=0x%x avg=%d,%d,%d\n", c, id, (int)w, (int)h, (unsigned)fmt, r, g, b);
}

static void (*o_ti2)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *) = nullptr;
static void h_ti2(GLenum t, GLint l, GLint ifmt, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty, const void *p) {
    auto fn_ = orig_or(o_ti2, "glTexImage2D", h_ti2); if (!fn_) return; TIMED(K_TEX, fn_(t, l, ifmt, w, h, b, f, ty, p));
    if (g_nogrss.load() && t == GL_TEXTURE_2D && l == 0) {
        int mx = std::max((int)w, (int)h);
        bool pv = (ifmt >= 0x8C00 && ifmt <= 0x8C03);
        if (mx >= 32 && !is_cmp((GLenum)ifmt) && !pv) raw_note((int)ifmt, (int)w, (int)h);
    }
}

static void (*o_cti2)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void *) = nullptr;
static void h_cti2(GLenum t, GLint l, GLenum f, GLsizei w, GLsizei h, GLint b, GLsizei n, const void *p) {
    if (l == 0) g_n_cti2++;
    if (t == GL_TEXTURE_2D) {
        GLuint zid = dz_id();
        if (dz_want(f, w, h, l, n, zid)) { dz_note(zid, f, w, h, "cti2"); p = g_zeros; }
    }
    auto fn_ = orig_or(o_cti2, "glCompressedTexImage2D", h_cti2); if (!fn_) return; TIMED(K_TEX, fn_(t, l, f, w, h, b, n, p));
    if (l == 0 && t == GL_TEXTURE_2D) { tmeta_set(tl_bound[tl_unit], w, h, f, 1); dgreen_probe(f, w, h, n, p); }
    tex_direct(t, l, f, w, h);
}

static void (*o_tsi2)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *) = nullptr;
static void h_tsi2(GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void *p) {
    auto fn_ = orig_or(o_tsi2, "glTexSubImage2D", h_tsi2); if (!fn_) return; TIMED(K_TEX, fn_(t, l, x, y, w, h, f, ty, p));
}

static void (*o_ctsi2)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLsizei, const void *) = nullptr;
static void h_ctsi2(GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLsizei n, const void *p) {
    if (t == GL_TEXTURE_2D) {
        GLuint zid = dz_id();
        if (dz_want(f, w, h, l, n, zid)) { dz_note(zid, f, w, h, "ctsi2"); p = g_zeros; }
    }
    auto fn_ = orig_or(o_ctsi2, "glCompressedTexSubImage2D", h_ctsi2); if (!fn_) return; TIMED(K_TEX, fn_(t, l, x, y, w, h, f, n, p));
    if (t == GL_TEXTURE_2D && l == 0 && x == 0 && y == 0) dgreen_probe(f, w, h, n, p);
}

static void (*o_ts3)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLsizei) = nullptr;
static void h_ts3(GLenum t, GLsizei lv, GLenum f, GLsizei w, GLsizei h, GLsizei d) {
    int n3 = ++g_n_ts3; bool c3 = is_cmp(f); if (c3) g_n_ts3_cmp++;
    if (n3 <= 25) L("TS3 target=0x%x lv=%d fmt=0x%x %dx%dx%d cmp=%d (not modified)\n", t, (int)lv, f, (int)w, (int)h, (int)d, c3 ? 1 : 0);
    if (t == GL_TEXTURE_2D_ARRAY || t == 0x8C1A) {
        GLuint aid = tl_arr[tl_unit];
        if (aid > 0 && aid < MAXTEX) tmeta_set(aid, w, h, f, lv);
    }
    auto fn_ = orig_or(o_ts3, "glTexStorage3D", h_ts3); if (!fn_) return; TIMED(K_TEX, fn_(t, lv, f, w, h, d));
}

/* ---------- v0.46: shader-program census + hot-reload draw kill ----------
   The Farm tufts survive every texture-side trick, including zeroing the alpha of the
   small RGBA tiles. That means the blades are drawn as geometry the texture path cannot
   neutralize, so the remaining lever is the draw call itself. Shader programs are few,
   so we census each program (draws + vertices, plus the texture bound at draw time) and
   let kill.txt drop chosen programs while the game runs: write the file, it is picked
   up within half a second, no restart and no rebuild. */
static std::atomic<GLuint> g_curprog{0};

/* glUseProgram is the only reliable way to know which shader a draw belongs to. */
static void (*o_up)(GLuint) = nullptr;
static void h_up(GLuint p) {
    g_curprog.store(p);
    g_curprog_grass.store(prog_is_grass(p) ? 1 : 0);
    auto f = orig_or(o_up, "glUseProgram", h_up);
    if (f) f(p);
}

struct Cens { GLuint prog; GLuint tex; unsigned long long verts; int draws; };
static Cens g_cens[256];
static int g_cens_n = 0;
static std::mutex g_cm;
static int64_t g_cens_t0 = 0;
static std::atomic<int> g_cens_dumps{0};

struct KillRule { GLuint prog; GLint minc; };
static KillRule g_kill[32];
static int g_kill_n = 0;
static int64_t g_kill_t0 = 0;

/* Runs on the GL thread only, so a plain compare/write is enough. */
static void kill_reload(void) {
    int64_t t = now_ns();
    if (g_kill_t0 && t - g_kill_t0 < 400000000LL) return;
    g_kill_t0 = t;
    FILE *f = fopen(KILLF, "r");
    if (!f) { g_kill_n = 0; return; }
    KillRule tmp[32];
    int n = 0;
    char line[160];
    while (n < 32 && fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        unsigned p = 0;
        int mc = 0;
        int got = sscanf(line, "%u:%d", &p, &mc);
        if (got < 1 || p == 0) continue;
        tmp[n].prog = (GLuint)p;
        tmp[n].minc = (GLint)mc;
        n++;
    }
    fclose(f);
    for (int i = 0; i < n; i++) g_kill[i] = tmp[i];
    g_kill_n = n;
}

static bool kill_match(GLsizei count) {
    GLuint p = g_curprog.load();
    if (!p) return false;
    for (int i = 0; i < g_kill_n; i++)
        if (g_kill[i].prog == p && (GLint)count >= g_kill[i].minc) return true;
    return false;
}

static void cens_add(GLuint prog, GLuint tex, GLsizei count, GLsizei inst) {
    unsigned long long v = (unsigned long long)(count > 0 ? count : 0) * (unsigned long long)(inst > 0 ? inst : 1);
    std::lock_guard<std::mutex> lk(g_cm);
    for (int i = 0; i < g_cens_n; i++)
        if (g_cens[i].prog == prog) { g_cens[i].verts += v; g_cens[i].draws++; return; }
    if (g_cens_n < 256) { g_cens[g_cens_n].prog = prog; g_cens[g_cens_n].tex = tex; g_cens[g_cens_n].verts = v; g_cens[g_cens_n].draws = 1; g_cens_n++; }
}

/* Dump a short window every 3 s. The interesting map only loads well after the lobby,
   so this has to keep going: 300 windows is ~15 minutes, about 200 KB of log. */
static const char *pnames_of(GLuint p);   /* v0.55: CEN lines carry names */
static void cens_dump(void) {
    if (!g_census.load()) return;
    if (g_cens_dumps.load() >= 300) return;
    int64_t t = now_ns();
    if (!g_cens_t0) { g_cens_t0 = t; return; }
    if (t - g_cens_t0 < 3000000000LL) return;
    Cens tmp[256];
    int n;
    { std::lock_guard<std::mutex> lk(g_cm); n = g_cens_n; for (int i = 0; i < n; i++) tmp[i] = g_cens[i]; g_cens_n = 0; }
    g_cens_t0 = t;
    int k = ++g_cens_dumps;
    for (int i = 1; i < n; i++) {
        Cens key = tmp[i];
        int j = i - 1;
        while (j >= 0 && tmp[j].verts < key.verts) { tmp[j + 1] = tmp[j]; j--; }
        tmp[j + 1] = key;
    }
    L("CENSUS #%d progs=%d\n", k, n);
    for (int i = 0; i < n && i < 40; i++)
        L("CEN prog=%u tex=%u draws=%d verts=%llu names=%s\n", tmp[i].prog, tmp[i].tex,
          tmp[i].draws, tmp[i].verts, pnames_of(tmp[i].prog));
}

/* v0.55: census.txt is now hot-reloadable, so a running match can be profiled without a
   restart. Turning it on starts a fresh 3 s window; CEN lines carry uniform names so a
   program that only appears through the v0.55 draw hooks can be identified in-match. */
static int64_t g_censcfg_t0 = 0;
static int g_cens_live = -1;
static void cens_reload(void) {
    int64_t t = now_ns();
    if (g_censcfg_t0 && t - g_censcfg_t0 < 1000000000LL) return;
    g_censcfg_t0 = t;
    int v = 0;
    FILE *f = fopen(CENSUSF, "r");
    if (f) { if (fscanf(f, "%d", &v) != 1) v = 0; fclose(f); }
    else return;
    v = v ? 1 : 0;
    if (v == g_cens_live) return;
    g_cens_live = v;
    g_census.store(v);
    if (v) {
        std::lock_guard<std::mutex> lk(g_cm);
        g_cens_n = 0;
        g_cens_t0 = 0;
        g_cens_dumps.store(0);
    }
}

/* ---------- v0.47: identify the grass program by name / draw signature ----------
   Shader program ids are allocated at runtime and differ between launches, so gk.txt is
   only a per-session override. Two id-independent rules replace it:
     - gkw.txt: comma-separated keywords matched against each program's active uniform
       and attribute names ("grass" by default). Names survive program binaries on the
       drivers we care about, and the match is cached per glUseProgram.
     - gksig.txt: 1 = skip programs whose rolling draw pattern is the grass shell's:
       many small batches per second with only a few dozen vertices each.
   TINY lines log every program that fits that signature, with its names, so a driver
   that strips names can still be identified and handled. */
typedef void (*PFN_GETPROGRAMIV)(GLuint, GLenum, GLint *);
typedef void (*PFN_GETACTIVEUNIFORM)(GLuint, GLuint, GLsizei, GLsizei *, GLint *, GLenum *, char *);
typedef void (*PFN_GETACTIVEATTRIB)(GLuint, GLuint, GLsizei, GLsizei *, GLint *, GLenum *, char *);
#ifndef GL_LINK_STATUS
#define GL_LINK_STATUS 0x8B82
#endif
#ifndef GL_ACTIVE_UNIFORMS
#define GL_ACTIVE_UNIFORMS 0x8B86
#endif
#ifndef GL_ACTIVE_ATTRIBUTES
#define GL_ACTIVE_ATTRIBUTES 0x8B89
#endif

static void *glfn(const char *n) {
    void *p = dlsym(RTLD_DEFAULT, n);
    if (!p) {
        typedef void *(*EGLGETPROC)(const char *);
        static EGLGETPROC egp = nullptr;
        if (!egp) {
            egp = (EGLGETPROC)dlsym(RTLD_DEFAULT, "eglGetProcAddress");
            if (!egp) {
                static void *eh = nullptr;
                if (!eh) eh = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
                if (eh) egp = (EGLGETPROC)dlsym(eh, "eglGetProcAddress");
            }
        }
        if (egp) p = egp(n);
    }
    if (!p) {
        static void *h = nullptr;
        if (!h) h = dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
        if (h) p = dlsym(h, n);
    }
    return p;
}

struct PNames { GLuint prog; char text[480]; };
static PNames g_pnames[384];
static std::atomic<int> g_pnames_n{0};
static std::mutex g_pnm;
static char g_kw[160] = "grass";
static char g_kw2[160] = "_DetailTex,_ColorAtten,_Scroll";
static std::mutex g_kwm;
static int64_t g_kw_t0 = 0, g_sig_t0 = 0;
static std::atomic<int> g_kw_dirty{0};

static char lower_ch(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static bool icontains(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] && lower_ch(p[i]) == lower_ch(needle[i])) i++;
        if (i == nl) return true;
    }
    return false;
}

static const char *pnames_of(GLuint p) {
    int n = g_pnames_n.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++) if (g_pnames[i].prog == p) return g_pnames[i].text;
    return "";
}

static bool kw_match(const char *names, const char *kw) {
    const char *p = kw;
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (!*p) break;
        const char *s = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
        size_t len = (size_t)(p - s);
        if (len) {
            char tok[64];
            if (len >= sizeof tok) len = sizeof tok - 1;
            memcpy(tok, s, len); tok[len] = 0;
            if (icontains(names, tok)) return true;
        }
    }
    return false;
}

static bool kw_match_all(const char *names, const char *kw) {
    /* Every token must be present. Used for the scrolling field shader, whose
       signature is _DetailTex + _ColorAtten + _Scroll. A single token like
       _DetailTex appears in too many effects to be safe on its own. */
    const char *p = kw;
    bool any = false;
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (!*p) break;
        const char *s = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
        size_t len = (size_t)(p - s);
        if (!len) continue;
        char tok[64];
        if (len >= sizeof tok) len = sizeof tok - 1;
        memcpy(tok, s, len); tok[len] = 0;
        if (!icontains(names, tok)) return false;
        any = true;
    }
    return any;
}

static void prog_introspect(GLuint p) {
    if (!p) return;
    static PFN_GETPROGRAMIV gp = nullptr;
    static PFN_GETACTIVEUNIFORM gu = nullptr;
    static PFN_GETACTIVEATTRIB ga = nullptr;
    static std::atomic<int> once{0};
    if (!gp) gp = (PFN_GETPROGRAMIV)glfn("glGetProgramiv");
    if (!gu) gu = (PFN_GETACTIVEUNIFORM)glfn("glGetActiveUniform");
    if (!ga) ga = (PFN_GETACTIVEATTRIB)glfn("glGetActiveAttrib");
    if (!gp) {
        if (!once.exchange(1)) L("PN unavailable: glGetProgramiv not found\n");
        return;
    }
    GLint linked = 0;
    gp(p, GL_LINK_STATUS, &linked);
    if (!linked) return;
    char text[480]; text[0] = 0; size_t used = 0;
    if (gu) {
        GLint n = 0; gp(p, GL_ACTIVE_UNIFORMS, &n);
        for (GLint i = 0; i < n && i < 24 && used < sizeof text - 48; i++) {
            char nm[96]; GLsizei len = 0; GLint sz = 0; GLenum ty = 0;
            gu(p, (GLuint)i, sizeof nm, &len, &sz, &ty, nm);
            if (len <= 0) continue;
            nm[len < (GLsizei)sizeof nm ? len : (GLsizei)sizeof nm - 1] = 0;
            int k = snprintf(text + used, sizeof text - used, "%s%s", used ? "," : "", nm);
            if (k > 0) used += (size_t)k;
        }
    }
    if (ga) {
        GLint n = 0; gp(p, GL_ACTIVE_ATTRIBUTES, &n);
        for (GLint i = 0; i < n && i < 16 && used < sizeof text - 48; i++) {
            char nm[96]; GLsizei len = 0; GLint sz = 0; GLenum ty = 0;
            ga(p, (GLuint)i, sizeof nm, &len, &sz, &ty, nm);
            if (len <= 0) continue;
            nm[len < (GLsizei)sizeof nm ? len : (GLsizei)sizeof nm - 1] = 0;
            int k = snprintf(text + used, sizeof text - used, "%s@%s", used ? "," : "", nm);
            if (k > 0) used += (size_t)k;
        }
    }
    text[sizeof text - 1] = 0;
    bool fresh = false;
    {
        std::lock_guard<std::mutex> lk(g_pnm);
        int n = g_pnames_n.load();
        int idx = -1;
        for (int i = 0; i < n; i++) if (g_pnames[i].prog == p) { idx = i; break; }
        if (idx >= 0) {
            /* v0.52: a program id can be relinked or reused for a different shader. The old
               code returned early here, so later draws were judged by a stale name list —
               that is how the field rule sometimes killed the operator or the houses. */
            if (strcmp(g_pnames[idx].text, text) != 0) {
                strncpy(g_pnames[idx].text, text, sizeof g_pnames[idx].text - 1);
                g_pnames[idx].text[sizeof g_pnames[idx].text - 1] = 0;
            }
        } else if (n < (int)(sizeof g_pnames / sizeof g_pnames[0])) {
            g_pnames[n].prog = p;
            strncpy(g_pnames[n].text, text, sizeof g_pnames[n].text - 1);
            g_pnames[n].text[sizeof g_pnames[n].text - 1] = 0;
            g_pnames_n.store(n + 1, std::memory_order_release);
            fresh = true;
        }
    }
    /* A relink can keep the same uniform names but change what the shader samples. */
    if (p < MAXTEX) {
        g_terr[p].store(0, std::memory_order_relaxed);
        g_fieldp[p].store(0, std::memory_order_relaxed);
        g_cardp[p].store(0, std::memory_order_relaxed);
        g_cardm[p].store(0, std::memory_order_relaxed);
        g_prepp[p].store(0, std::memory_order_relaxed);
    }
    if (fresh) {
        static std::atomic<int> pnlog{0};
        if (pnlog++ < 300) L("PN prog=%u names=%s\n", p, text);
    }
}

static bool prog_is_grass(GLuint p) {
    if (!p) return false;
    const char *names = pnames_of(p);
    if (!*names) { prog_introspect(p); names = pnames_of(p); }
    if (!*names) return false;
    char kw[160];
    {
        std::lock_guard<std::mutex> lk(g_kwm);
        memcpy(kw, g_kw, sizeof kw); kw[sizeof kw - 1] = 0;
    }
    bool m = kw_match(names, kw);
    if (m) {
        /* v0.48: log each program the name rule catches, once, so the log says what it killed. */
        static GLuint seen[128];
        static int seen_n = 0;
        static std::mutex sm;
        bool fresh = false;
        { std::lock_guard<std::mutex> lk(sm);
          bool have = false;
          for (int i = 0; i < seen_n; i++) if (seen[i] == p) { have = true; break; }
          if (!have && seen_n < (int)(sizeof seen / sizeof seen[0])) { seen[seen_n++] = p; fresh = true; } }
        if (fresh) L("KWMATCH prog=%u kw=%s rule=kw names=%s\n", p, kw, names);
    }
    return m;
}

/* v0.52: the scrolling-field signature (_DetailTex + _ColorAtten + _Scroll) is a *name*
   fact, but the same program also draws the operator body and props in other scenes, so
   the name alone must never drop a draw (v0.50 proved that breaks a whole match). The
   program only gets the v0.52 field treatment (blanking its small green card textures)
   while such a texture is actually bound; no draw is ever skipped for it. The name test is
   cached per program id with an epoch tag; relinks and gkw2 edits invalidate it. */
/* v0.53: vegetation card programs that are not the scrolling field shader. The billboard
   shaders (_PosZOffset, used for grass/leaf cards) and the grass shader itself draw
   alpha-tested cards; their bound green textures are blanked per draw, so nothing is ever
   skipped and no depth/shadow pass can be left rendering black. Flow/Twist billboards are
   excluded: those are the loot beams, and green rarity beams must stay. */
static bool prog_is_cards(GLuint p) {
    if (!p || p >= MAXTEX) return false;
    int ep = g_rule_epoch.load(std::memory_order_relaxed) & 63;
    uint8_t v = g_cardp[p].load(std::memory_order_relaxed);
    if ((int)(v >> 2) == ep) return (v & 3) == 1;
    const char *names = pnames_of(p);
    if (!*names) { prog_introspect(p); names = pnames_of(p); }
    if (!*names) return false;
    bool flow = icontains(names, "_FlowTex") || icontains(names, "_TwistTex");
    bool c = !flow && (icontains(names, "_PosZOffset") || prog_is_grass(p));
    g_cardp[p].store((uint8_t)((ep << 2) | (c ? 1 : 2)), std::memory_order_relaxed);
    return c;
}

/* v0.53b: programs whose unit 0 is the visible card albedo. The dry/beige tufts use the
   same card meshes as the green ones, but their atlas average is not green, so the green
   test never blanked them. On this vegetation billboard family (_MainTex,_PosZOffset...)
   and on the grass shader itself, unit 0 is always the card texture, so it is blanked
   unconditionally. Programs that carry a mask or dissolve texture are effects rather than
   foliage and keep the green-only rule; loot beams are excluded, and the character shader
   (_MPCharacter.../_BumpMapPakced) can never qualify. */
static bool prog_main_card(GLuint p) {
    if (!p || p >= MAXTEX) return false;
    int ep = g_rule_epoch.load(std::memory_order_relaxed) & 63;
    uint8_t v = g_cardm[p].load(std::memory_order_relaxed);
    if ((int)(v >> 2) == ep) return (v & 3) == 1;
    const char *names = pnames_of(p);
    if (!*names) { prog_introspect(p); names = pnames_of(p); }
    if (!*names) return false;
    bool m = false;
    if (!icontains(names, "_FlowTex") && !icontains(names, "_TwistTex") &&
        !icontains(names, "_MaskTex") && !icontains(names, "_DissoveTex") &&
        !icontains(names, "_MPCharacter") && !icontains(names, "_BumpMapPakced")) {
        if (icontains(names, "_GrassVertexProperties")) m = true;
        else if (strncmp(names, "_MainTex,_PosZOffset", 20) == 0) m = true;
    }
    g_cardm[p].store((uint8_t)((ep << 2) | (m ? 1 : 2)), std::memory_order_relaxed);
    return m;
}

/* v0.55c: the dry-straw cards are submitted as a two-program pair over one atlas:
   a minimal instanced alpha-cutout pass (_MainTex + _Cutoff, no lighting, no normals)
   that writes depth, and the lit _GrassVertexProperties pass on top of it. Killing the
   cutout pass removes every straw card cleanly (v0.55 in-match test), while killing or
   blanking the lit pass leaves black silhouettes or changes nothing. So the removal is
   done on the cutout pass: its _MainTex is swapped for the transparent clear tile at
   bind time, alphaClip discards every fragment, no depth is written and the lit pass
   draws nothing. The dgreen_begin atlas gate keeps the foliage prepass (same uniform
   set, different atlas) and all other cutout meshes untouched. */
static bool prog_cutout_inst(GLuint p) {
    if (!p || p >= MAXTEX) return false;
    int ep = g_rule_epoch.load(std::memory_order_relaxed) & 63;
    uint8_t v = g_prepp[p].load(std::memory_order_relaxed);
    if ((int)(v >> 2) == ep) return (v & 3) == 1;
    const char *names = pnames_of(p);
    if (!*names) { prog_introspect(p); names = pnames_of(p); }
    if (!*names) return false;
    bool m = strncmp(names, "_MainTex,", 9) == 0 &&
             icontains(names, "_Cutoff") &&
             icontains(names, "@in_INSTMATRIX0") &&
             !icontains(names, "@in_NORMAL0") &&
             !icontains(names, "unity_SHC") &&
             !icontains(names, "_GrassVertexProperties") &&
             !icontains(names, "_PosZOffset") &&
             !icontains(names, "_FlowTex") &&
             !icontains(names, "_TwistTex");
    g_prepp[p].store((uint8_t)((ep << 2) | (m ? 1 : 2)), std::memory_order_relaxed);
    return m;
}

static bool prog_is_field(GLuint p) {
    if (!p || p >= MAXTEX) return false;
    int ep = g_rule_epoch.load(std::memory_order_relaxed) & 63;
    uint8_t v = g_fieldp[p].load(std::memory_order_relaxed);
    if ((int)(v >> 2) == ep) return (v & 3) == 1;
    const char *names = pnames_of(p);
    if (!*names) { prog_introspect(p); names = pnames_of(p); }
    if (!*names) return false;                    /* not linked yet: do not cache */
    char kw2[160];
    {
        std::lock_guard<std::mutex> lk(g_kwm);
        memcpy(kw2, g_kw2, sizeof kw2); kw2[sizeof kw2 - 1] = 0;
    }
    bool m = kw_match_all(names, kw2);
    g_fieldp[p].store((uint8_t)((ep << 2) | (m ? 1 : 2)), std::memory_order_relaxed);
    return m;
}

/* v0.52: program ids are recycled. Dropping the cached uniform list here keeps the keyword
   rules from judging a fresh program with an old program's names. */
static void (*o_dp)(GLuint) = nullptr;
static void h_dp(GLuint p) {
    if (p) {
        if (p < MAXTEX) {
            g_terr[p].store(0, std::memory_order_relaxed);
            g_fieldp[p].store(0, std::memory_order_relaxed);
            g_cardp[p].store(0, std::memory_order_relaxed);
            g_cardm[p].store(0, std::memory_order_relaxed);
            g_prepp[p].store(0, std::memory_order_relaxed);
        }
        std::lock_guard<std::mutex> lk(g_pnm);
        int n = g_pnames_n.load();
        for (int i = 0; i < n; i++) if (g_pnames[i].prog == p) {
            g_pnames[i] = g_pnames[n - 1];
            g_pnames_n.store(n - 1, std::memory_order_release);
            break;
        }
    }
    auto f = orig_or(o_dp, "glDeleteProgram", h_dp);
    if (f) f(p);
}

static void kw_reload(void) {
    int64_t t = now_ns();
    if (g_kw_t0 && t - g_kw_t0 < 2000000000LL) return;
    g_kw_t0 = t;
    char v[160] = "grass";
    FILE *f = fopen(GKWF, "r");
    if (f) {
        if (fgets(v, sizeof v, f)) {
            size_t n = strlen(v);
            while (n && (v[n - 1] == '\n' || v[n - 1] == '\r')) v[--n] = 0;
        } else v[0] = 0;
        fclose(f);
    } else {
        f = fopen(GKWF, "w");
        if (f) { fprintf(f, "grass\n"); fclose(f); }
    }
    char v2[160] = "_DetailTex,_ColorAtten,_Scroll";
    f = fopen(GKW2F, "r");
    if (f) {
        if (fgets(v2, sizeof v2, f)) {
            size_t n = strlen(v2);
            while (n && (v2[n - 1] == '\n' || v2[n - 1] == '\r')) v2[--n] = 0;
        } else v2[0] = 0;
        fclose(f);
    } else {
        f = fopen(GKW2F, "w");
        if (f) { fprintf(f, "_DetailTex,_ColorAtten,_Scroll\n"); fclose(f); }
    }
    std::lock_guard<std::mutex> lk(g_kwm);
    bool dirty = false;
    if (strcmp(v, g_kw) != 0) {
        strncpy(g_kw, v, sizeof g_kw - 1);
        g_kw[sizeof g_kw - 1] = 0;
        dirty = true;
    }
    if (strcmp(v2, g_kw2) != 0) {
        strncpy(g_kw2, v2, sizeof g_kw2 - 1);
        g_kw2[sizeof g_kw2 - 1] = 0;
        dirty = true;
    }
    if (dirty) {
        g_kw_dirty.store(1);
        g_rule_epoch.fetch_add(1);      /* v0.52: g_fieldp entries become stale */
    }
}

static void gtex_clear(void);

/* v0.51: dgreen.txt is hot: turning it off restores the original splat textures on the next frame. */
static int64_t g_dg_t0 = 0;
static void dgreen_reload(void) {
    int64_t t = now_ns();
    if (g_dg_t0 && t - g_dg_t0 < 1000000000LL) return;
    g_dg_t0 = t;
    FILE *f = fopen(DGREENF, "r");
    if (f) { int v = 1; if (fscanf(f, "%d", &v) == 1) g_dgreen = v ? 1 : 0; fclose(f); }
    else { g_dgreen = 1; f = fopen(DGREENF, "w"); if (f) { fprintf(f, "1\n"); fclose(f); } }
    f = fopen(DTERRALLF, "r");
    if (f) { int v = 1; if (fscanf(f, "%d", &v) == 1) g_dterrall = v ? 1 : 0; fclose(f); }
    else { g_dterrall = 0; f = fopen(DTERRALLF, "w"); if (f) { fprintf(f, "0\n"); fclose(f); } }
    f = fopen(PSKIPF, "r");
    if (f) { int v = 0; if (fscanf(f, "%d", &v) == 1) g_pskip = v ? 1 : 0; fclose(f); }
    else { g_pskip = 0; f = fopen(PSKIPF, "w"); if (f) { fprintf(f, "0\n"); fclose(f); } }
}

static void sig_reload(void) {
    int64_t t = now_ns();
    if (g_sig_t0 && t - g_sig_t0 < 2000000000LL) return;
    g_sig_t0 = t;
    FILE *f = fopen(GKSIGF, "r");
    if (f) {
        int v = 0;
        if (fscanf(f, "%d", &v) == 1) g_gksig = v ? 1 : 0;
        fclose(f);
    } else {
        g_gksig = 0;
        f = fopen(GKSIGF, "w");
        if (f) { fprintf(f, "0\n"); fclose(f); }
    }
    f = fopen(GTEXF, "r");
    if (f) {
        int v = 0;
        if (fscanf(f, "%d", &v) == 1) {
            v = std::max(0, std::min(v, 4096));
            int old = g_gtexthr.exchange(v);
            /* v0.49: gtex = 0 is a true live off switch: forget every promoted pass so
               the next frame draws normally. Raising it again starts a fresh window. */
            if (v == 0 && old != 0) gtex_clear();
        }
        fclose(f);
    } else {
        g_gtexthr = 0;
        f = fopen(GTEXF, "w");
        if (f) { fprintf(f, "0\n"); fclose(f); }
    }
}

struct Tiny { GLuint prog; GLuint tex; unsigned long long verts; int draws; };
static Tiny g_tiny[256];
static int g_tiny_n = 0;
static std::mutex g_tm;
static int64_t g_tiny_t0 = 0;
static std::atomic<int> g_tiny_dumps{0};

static void tiny_add(GLuint prog, GLuint tex, GLsizei count, GLsizei inst) {
    unsigned long long v = (unsigned long long)(count > 0 ? count : 0) * (unsigned long long)(inst > 0 ? inst : 1);
    std::lock_guard<std::mutex> lk(g_tm);
    for (int i = 0; i < g_tiny_n; i++)
        if (g_tiny[i].prog == prog) { g_tiny[i].verts += v; g_tiny[i].draws++; return; }
    if (g_tiny_n < 256) {
        g_tiny[g_tiny_n].prog = prog; g_tiny[g_tiny_n].tex = tex;
        g_tiny[g_tiny_n].verts = v; g_tiny[g_tiny_n].draws = 1; g_tiny_n++;
    }
}

static bool tiny_should_skip(GLuint prog, GLsizei count) {
    if (!g_gksig.load()) return false;
    if (count <= 0 || count > 64) return false;
    std::lock_guard<std::mutex> lk(g_tm);
    for (int i = 0; i < g_tiny_n; i++) {
        if (g_tiny[i].prog != prog) continue;
        if (g_tiny[i].draws < 40) return false;
        return ((double)g_tiny[i].verts / (double)g_tiny[i].draws) <= 48.0;
    }
    return false;
}

static void tiny_dump(void) {
    int64_t t = now_ns();
    if (!g_tiny_t0) { g_tiny_t0 = t; return; }
    if (t - g_tiny_t0 < 2000000000LL) return;
    Tiny tmp[256]; int n;
    { std::lock_guard<std::mutex> lk(g_tm); n = g_tiny_n; for (int i = 0; i < n; i++) tmp[i] = g_tiny[i]; g_tiny_n = 0; }
    g_tiny_t0 = t;
    int k = ++g_tiny_dumps;
    if (k > 3000) return;
    L("TINY #%d progs=%d\n", k, n);
    for (int i = 1; i < n; i++) {
        Tiny key = tmp[i]; int j = i - 1;
        while (j >= 0 && tmp[j].draws < key.draws) { tmp[j + 1] = tmp[j]; j--; }
        tmp[j + 1] = key;
    }
    int shown = 0;
    for (int i = 0; i < n && shown < 40; i++) {
        if (tmp[i].draws < 20) continue;
        double avg = (double)tmp[i].verts / (double)tmp[i].draws;
        if (avg > 64.0) continue;
        L("TINY prog=%u draws=%d verts=%llu avg=%.1f tex=%u names=%s\n",
          tmp[i].prog, tmp[i].draws, tmp[i].verts, avg, tmp[i].tex, pnames_of(tmp[i].prog));
        shown++;
    }
}

/* ---------- v0.48: grass pass detection by texture usage ----------
   Name matching (gkw) only catches a pass whose active uniforms mention grass, and
   program ids change every launch. This rule is independent of both: any program that
   draws gtex.txt quads per window using a texture No Grass already collapsed is a grass
   pass, and all of its draws are dropped from then on. Terrain chunks draw such a
   texture once or twice per window; grass tufts draw it hundreds of times, so the
   threshold separates them. */
static GLuint g_gprog[128];
static int g_gprog_n = 0;
static std::mutex g_gpm;
struct GTexDraw { GLuint prog; GLuint tex; int draws; unsigned long long verts; };
static GTexDraw g_gt[256];
static int g_gt_n = 0;
static std::mutex g_gtm;
static int64_t g_gt_t0 = 0;

static void gtex_clear(void) {
    std::lock_guard<std::mutex> lk(g_gpm);
    g_gprog_n = 0;
}

static bool prog_is_gtex(GLuint p) {
    if (!p || g_gtexthr.load() <= 0) return false;
    std::lock_guard<std::mutex> lk(g_gpm);
    for (int i = 0; i < g_gprog_n; i++) if (g_gprog[i] == p) return true;
    return false;
}

static bool gprog_add(GLuint prog) {
    std::lock_guard<std::mutex> lk(g_gpm);
    for (int j = 0; j < g_gprog_n; j++) if (g_gprog[j] == prog) return false;
    if (g_gprog_n >= (int)(sizeof g_gprog / sizeof g_gprog[0])) return false;
    g_gprog[g_gprog_n++] = prog;
    return true;
}

/* Evaluate the window that just ended: a grass pass is a program that issues many
   tiny draws of a collapsed grass texture (tuft quads are 6-12 vertices). Large
   terrain chunks that also sample the texture have hundreds of vertices per draw
   and are left alone. */
static void gtex_window(void) {
    GTexDraw tmp[256];
    int n;
    { std::lock_guard<std::mutex> lk(g_gtm); n = g_gt_n; for (int i = 0; i < n; i++) tmp[i] = g_gt[i]; g_gt_n = 0; }
    int thr = g_gtexthr.load();
    static std::atomic<int> gtexlogs{0};
    for (int i = 0; i < n; i++) {
        if (tmp[i].draws < 20) continue;
        double avg = (double)tmp[i].verts / (double)tmp[i].draws;
        if (gtexlogs < 300)
            L("GTEXWIN prog=%u draws=%d avg=%.1f tex=%u names=%s\n", tmp[i].prog, tmp[i].draws, avg, tmp[i].tex, pnames_of(tmp[i].prog));
        gtexlogs++;
        if (thr > 0 && tmp[i].draws >= thr && avg <= 24.0) {
            if (gprog_add(tmp[i].prog))
                L("GTEXADD prog=%u draws=%d avg=%.1f tex=%u names=%s\n", tmp[i].prog, tmp[i].draws, avg, tmp[i].tex, pnames_of(tmp[i].prog));
        }
    }
}

static void gtex_note(GLuint prog, GLuint tex, GLsizei count, GLsizei inst) {
    if (!prog || !tex) return;
    if (g_gtexthr.load() <= 0) return;
    int64_t t = now_ns();
    if (!g_gt_t0) g_gt_t0 = t;
    else if (t - g_gt_t0 >= 2000000000LL) { gtex_window(); g_gt_t0 = t; }
    unsigned long long v = (unsigned long long)(count > 0 ? count : 0) * (unsigned long long)(inst > 0 ? inst : 1);
    std::lock_guard<std::mutex> lk(g_gtm);
    int i = 0;
    for (; i < g_gt_n; i++) if (g_gt[i].prog == prog) break;
    if (i == g_gt_n && g_gt_n < 256) {
        g_gt[g_gt_n].prog = prog; g_gt[g_gt_n].tex = tex;
        g_gt[g_gt_n].draws = 0; g_gt[g_gt_n].verts = 0;
        g_gt_n++;
    }
    if (i < g_gt_n) { g_gt[i].draws++; g_gt[i].verts += v; }
}

/* ---------- v0.45: draw-call probe + optional grass draw skipping ----------
   Farm/Estate grass is instanced geometry: collapsing its texture only recolours the
   blades, the silhouette is mesh. No Grass therefore also probes each draw, records
   which textures the foliage draws sample, and (gdraw.txt >= 1) drops instanced draws
   that sample a texture it already collapsed. gdraw=0 keeps it observation-only. */
static std::mutex g_drawm;
struct DrawSeen { GLuint id; int n; };
static DrawSeen g_dseen[192];
static int g_dseen_n = 0;

/* 0 = table full, 1 = first sighting, 2.. = repeat count */
static int draw_note(GLuint id) {
    std::lock_guard<std::mutex> lk(g_drawm);
    for (int i = 0; i < g_dseen_n; i++) if (g_dseen[i].id == id) return ++g_dseen[i].n;
    if (g_dseen_n < 192) { g_dseen[g_dseen_n].id = id; g_dseen[g_dseen_n].n = 1; g_dseen_n++; return 1; }
    return 0;
}

/* Returns true when the draw should be dropped. Always logs new texture/draw pairs. */
static bool draw_probe(const char *fn, GLsizei count, GLsizei inst) {
    if (!g_nogrss.load()) return false;
    g_draws++;
    kill_reload();
    cens_reload();
    if (kill_match(count)) { g_dskip++; g_khit++; return true; }
    /* v0.47: id-independent rules. The keyword match is cached in h_up; the signature
       rule looks at this program's rolling draw/vertex stats. */
    kw_reload();
    sig_reload();
    dgreen_reload();
    if (g_kw_dirty.exchange(0)) g_curprog_grass.store(prog_is_grass(g_curprog.load()) ? 1 : 0);
    /* v0.53: never drop a grass draw. Skipping the colour pass left the depth/shadow pass
       drawing the same mesh with no texture, which is what produced the black grass
       silhouettes. Grass programs are now handled by blanking their bound textures at
       bind time in dgreen_begin, exactly like the field cards. */
    if (prog_is_gtex(g_curprog.load())) { g_dskip++; g_texhit++; return true; }
    if (tiny_should_skip(g_curprog.load(), count)) { g_dskip++; g_sighit++; return true; }
    /* v0.46: the Farm/Estate tufts are a separate "grass shell" pass. Its shader program is
       tiny (a handful of draws per frame) so no size or texture rule ever caught it, but
       dropping its draws removes every tuft at every distance and leaves the terrain, its
       baked shading, buildings, vehicles, loot and the HUD untouched. */
    if (count > 0 && g_gk.load() > 0 && g_curprog.load() == (GLuint)g_gk.load()) {
        g_dskip++; g_gkhit++; return true;
    }
    GLuint grass_id = 0, cand_id = 0, arr_id = 0, any_id = 0;
    for (int u = 0; u < 8; u++) {
        GLuint id = tl_bound[u];
        if (id && id < MAXTEX) {
            if (!any_id && g_mtw[id].load()) any_id = id;
            if (!grass_id && g_gr[id].load()) grass_id = id;
            if (!cand_id) {
                int f = g_mtfmt[id].load();
                /* RGBA compressed textures big enough to be foliage that No Grass has not caught yet */
                if ((f == 37496 || f == 37497) && g_mtw[id].load() >= 512) cand_id = id;
            }
        }
        if (!arr_id && tl_arr[u]) arr_id = tl_arr[u];
    }
    /* v0.55c fallback (pskip.txt): drop the straw's paired cutout pass instead of blanking its
       atlas. kill.txt proved dropping this program removes every card cleanly, and the atlas
       gate keeps the foliage prepass (same uniform set, different atlas) alive. */
    if (g_pskip.load() && prog_cutout_inst(g_curprog.load())) {
        for (int u = 0; u < 8; u++) {
            GLuint id = tl_bound[u];
            if (id && id < MAXTEX && g_gatlas[id].load()) {
                g_dskip++; g_pskiphit++; return true;
            }
        }
    }
    tiny_add(g_curprog.load(), any_id, count, inst);
    tiny_dump();
    if (grass_id) gtex_note(g_curprog.load(), grass_id, count, inst);
    bool skip = false;
    if (g_census.load()) {
        GLuint ctex = 0;
        for (int u = 0; u < 8 && !ctex; u++) {
            GLuint id = tl_bound[u];
            if (id && id < MAXTEX && g_mtw[id].load()) ctex = id;
        }
        cens_add(g_curprog.load(), ctex, count, inst);
        cens_dump();
    }
    int mode = g_gdraw.load();
    if (grass_id) {
        int gmax = std::max((int)g_mtw[grass_id].load(), (int)g_mth[grass_id].load());
        if (mode >= 1 && inst >= g_gdmin.load() && count <= g_gdcnt.load() && gmax <= g_gdsz.load()) skip = true;
        else if (mode >= 2) skip = true;
    }
    if (skip) g_dskip++;
    /* Log sparingly: three lines per texture name, hard cap on total probe lines. */
    int n = g_dprobe.load();
    if (n < 300) {
        if (grass_id) {
            int c = draw_note(grass_id);
            if (c > 0 && c <= 3) {
                if (g_dprobe++ < 300)
                    L("DRAW %s prog=%u tex=%u %dx%d fmt=0x%x lv=%d count=%d inst=%d skip=%d\n", fn,
                      g_curprog.load(), grass_id, (int)g_mtw[grass_id].load(), (int)g_mth[grass_id].load(),
                      (int)g_mtfmt[grass_id].load(), (int)g_mtlv[grass_id].load(),
                      (int)count, (int)inst, skip ? 1 : 0);
            }
        } else if (cand_id) {
            int c = draw_note(cand_id);
            if (c > 0 && c <= 3) {
                if (g_dprobe++ < 300)
                    L("DRAWC %s tex=%u %dx%d fmt=0x%x lv=%d count=%d inst=%d\n", fn,
                      cand_id, (int)g_mtw[cand_id].load(), (int)g_mth[cand_id].load(),
                      (int)g_mtfmt[cand_id].load(), (int)g_mtlv[cand_id].load(),
                      (int)count, (int)inst);
            }
        } else if (arr_id) {
            int c = draw_note(arr_id);
            if (c > 0 && c <= 3) {
                if (g_dprobe++ < 300)
                    L("DRAWA %s tex=%u %dx%d fmt=0x%x lv=%d count=%d inst=%d\n", fn,
                      arr_id, (int)g_mtw[arr_id].load(), (int)g_mth[arr_id].load(),
                      (int)g_mtfmt[arr_id].load(), (int)g_mtlv[arr_id].load(),
                      (int)count, (int)inst);
            }
        }
    }
    return skip;
}

/* ---------- v0.51/v0.52: landscape de-green + field blanking ----------
   The last grass is painted by two shaders that never bind a texture the grass rule owns:
   the landscape shader (Splat/Heightmap/LandscapeMap uniforms) paints the ground from its
   splat textures, and the scrolling field shader (_DetailTex + _ColorAtten + _Scroll)
   draws the wheat/grass cards. Neither pass may be dropped by name: the same programs also
   draw the operator body, props and house parts in other scenes (v0.50 proved that removes
   them from whole matches). So the fix is per draw, at bind time: large green landscape
   splats are swapped for a dirt tile, and the small green card textures of the field pass
   are swapped for a transparent dirt-coloured tile (invisible when alpha is honoured,
   dirt when it is not, never black). The originals are restored right after the draw.
   Texture objects are never modified, so a bad mip cannot render black, and PVRTC never
   reaches this code. */
static GLuint g_dirt_id = 0, g_clear_id = 0;
static int g_dirt_tried = 0, g_clear_tried = 0;
static std::mutex g_dirtm;

static GLuint solid_tile(bool opaque, const char *tag) {
    auto gen = (void (*)(GLsizei, GLuint *))real_sym("glGenTextures");
    auto act = orig_or(o_act, "glActiveTexture", h_act);
    auto bnd = orig_or(o_bind, "glBindTexture", h_bind);
    auto up  = orig_or(o_ti2, "glTexImage2D", h_ti2);
    auto tp  = orig_or(real_tp, "glTexParameteri", h_tp);
    auto gmip = (void (*)(GLenum))real_sym("glGenerateMipmap");
    if (!gen || !act || !bnd || !up || !tp) return 0;
    GLuint id = 0;
    gen(1, &id);
    if (!id) return 0;
    static unsigned char px[64 * 64 * 4];
    for (int y = 0; y < 64; y++) {
        for (int x = 0; x < 64; x++) {
            unsigned char *d = px + (y * 64 + x) * 4;
            unsigned n = (unsigned)x * 374761393u + (unsigned)y * 668265263u;
            n = (n ^ (n >> 13)) * 1274126177u; n ^= n >> 16;
            int v = (int)(n % 45u) - 22;
            int rr = 104 + v, gg = 86 + v * 3 / 4, bb = 60 + v / 2;
            d[0] = (unsigned char)(rr < 0 ? 0 : rr > 255 ? 255 : rr);
            d[1] = (unsigned char)(gg < 0 ? 0 : gg > 255 ? 255 : gg);
            d[2] = (unsigned char)(bb < 0 ? 0 : bb > 255 ? 255 : bb);
            /* The field tile is transparent, but its colour is still dirt: if a material
               ignores alpha the cards turn dirt-coloured instead of black. */
            d[3] = opaque ? 255 : 0;
        }
    }
    int su = tl_unit;
    GLuint sb = tl_bound[su];
    act(GL_TEXTURE0);
    bnd(GL_TEXTURE_2D, id);
    up(GL_TEXTURE_2D, 0, 0x8058 /* GL_RGBA8 */, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    if (gmip) gmip(GL_TEXTURE_2D);      /* complete mip chain: a bound sampler object can ask for any filter */
    tp(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    tp(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    tp(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    tp(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    bnd(GL_TEXTURE_2D, sb);
    act((GLenum)(GL_TEXTURE0 + su));
    L("%s tile id=%u 64x64 RGBA8\n", tag, id);
    return id;
}

static GLuint dirt_tex(void) {
    if (g_dirt_id || g_dirt_tried) return g_dirt_id;
    std::lock_guard<std::mutex> lk(g_dirtm);
    if (g_dirt_id || g_dirt_tried) return g_dirt_id;
    g_dirt_tried = 1;
    g_dirt_id = solid_tile(true, "DGREEN dirt");
    return g_dirt_id;
}

static GLuint clear_tex(void) {
    if (g_clear_id || g_clear_tried) return g_clear_id;
    std::lock_guard<std::mutex> lk(g_dirtm);
    if (g_clear_id || g_clear_tried) return g_clear_id;
    g_clear_tried = 1;
    g_clear_id = solid_tile(false, "DFIELD clear");
    return g_clear_id;
}

static bool terrain_prog_name(GLuint p) {
    if (!p || p >= MAXTEX) return false;
    int v = g_terr[p].load(std::memory_order_relaxed);
    if (v) return v == 1;
    const char *nm = pnames_of(p);
    if (!*nm) return false;
    bool t = icontains(nm, "_Splat1") || icontains(nm, "_Splat2") || icontains(nm, "_Splat3")
          || icontains(nm, "_LandscapeMap") || icontains(nm, "LandscapeLodInfo");
    g_terr[p].store(t ? 1 : 2, std::memory_order_relaxed);
    return t;
}

static void flat_late_apply(void) {
    if (!g_flat.load()) return;
    if (!g_inmatch.load()) {
        GLuint p = g_curprog.load();
        if (!terrain_prog_name(p)) return;
        g_inmatch.store(1);
        L("FLATGATE match detected prog=%u: Flat is now applied to in-match draws\n", p);
    }
    if (g_fpendn.load(std::memory_order_relaxed) <= 0) return;
    auto act = orig_or(o_act, "glActiveTexture", h_act);
    auto tp = orig_or(real_tp, "glTexParameteri", h_tp);
    if (!act || !tp) return;
    int done = 0;
    for (int u = 0; u < 8; u++) {
        GLuint id = tl_bound[u];
        if (!id || id >= MAXTEX) continue;
        if (!g_fpend[id].load(std::memory_order_relaxed)) continue;
        if (g_fpend[id].exchange(0) == 0) continue;
        int base = (int)g_fbase[id].load();
        act((GLenum)(GL_TEXTURE0 + u));
        tp(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, base);
        tp(GL_TEXTURE_2D, TEX_MAX_LEVEL, base);
        tp(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        tp(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        g_tf[id] = 1; g_flagged++;
        int n = ++g_applied;
        if (n <= 100 || n % 500 == 0)
            L("FLATLATE #%d id=%u %dx%d base=%d\n", n, id, (int)g_mtw[id].load(), (int)g_mth[id].load(), base);
        done++;
    }
    if (done) {
        g_fpendn.fetch_sub(done);
        act((GLenum)(GL_TEXTURE0 + tl_unit));
    }
}

struct DSwap { int n; int unit[8]; GLuint id[8]; };
static thread_local DSwap tl_dsw;

static void dgreen_begin(void) {
    flat_late_apply();
    DSwap &s = tl_dsw;
    s.n = 0;
    if (!g_nogrss.load()) return;
    GLuint p = g_curprog.load();
    bool terr = g_dgreen.load() && terrain_prog_name(p);
    bool fld = !terr && prog_is_field(p);
    bool card = !terr && !fld && prog_is_cards(p);
    bool cmain = card && prog_main_card(p);
    bool gmain = card && icontains(pnames_of(p), "_GrassVertexProperties");
    bool pcut = !terr && !fld && !card && g_dgreen.load() && prog_cutout_inst(p);
    if (!terr && !fld && !card && !pcut) return;
    /* Diagnostic: the first few draws of each program list every bound texture, so the log
       shows whether a green texture is present on units 0..7 — in the lobby as well as in
       a match (a global cap would be used up by the lobby alone). GL thread only. */
    struct DSeen { GLuint p; int n; };
    static DSeen dterr_seen[24], dfield_seen[24], dcard_seen[24], dprep_seen[24];
    static int dterr_n = 0, dfield_n = 0, dcard_n = 0, dprep_n = 0;
    DSeen *tab = terr ? dterr_seen : (fld ? dfield_seen : (pcut ? dprep_seen : dcard_seen));
    int &tn = terr ? dterr_n : (fld ? dfield_n : (pcut ? dprep_n : dcard_n));
    int di = -1;
    for (int i = 0; i < tn; i++) if (tab[i].p == p) { di = i; break; }
    if (di < 0 && tn < 24) { tab[tn].p = p; tab[tn].n = 0; di = tn++; }
    if (di >= 0 && ++tab[di].n <= 6) {
        char b[256]; int o = 0;
        for (int u = 0; u < 8 && o < 200; u++) {
            GLuint id = tl_bound[u];
            int sz = (id && id < MAXTEX) ? (int)g_mtw[id].load() : 0;
            unsigned fm = (id && id < MAXTEX) ? (unsigned)g_mtfmt[id].load() : 0;
            bool gr = (id && id < MAXTEX && g_green[id].load());
            bool st = (id && id < MAXTEX && g_gatlas[id].load());
            int w = snprintf(b + o, sizeof b - (size_t)o, " u%d:%u/%d/0x%x%s%s", u, id, sz, fm,
                             gr ? "G" : "", st ? "S" : "");
            if (w > 0) o += w;
        }
        b[o < (int)sizeof b ? o : (int)sizeof b - 1] = 0;
        L("%s prog=%u%s\n", terr ? "DTERR" : (fld ? "DFIELD" : (pcut ? "DPREP" : "DCARD")), p, b);
    }
    /* v0.55c: remember every texture the _GrassVertexProperties colour pass binds. Its paired
       cutout pass shares its uniform list with the foliage prepass, so the atlas is the only
       reliable way to tell the dry-straw depth pass from the tree/leaf depth pass. */
    if (gmain) {
        GLuint id = tl_bound[0];
        if (id && id < MAXTEX) g_gatlas[id].store(1, std::memory_order_relaxed);
    }
    GLuint tile = terr ? dirt_tex() : clear_tex();
    if (!tile) return;
    auto act = orig_or(o_act, "glActiveTexture", h_act);
    auto bnd = orig_or(o_bind, "glBindTexture", h_bind);
    if (!act || !bnd) return;
    for (int u = 0; u < 8 && s.n < 8; u++) {
        GLuint id = tl_bound[u];
        if (!id || id >= MAXTEX || id == tile) continue;
        int mx = std::max((int)g_mtw[id].load(), (int)g_mth[id].load());
        /* v0.54b: unit 2 is the only diffuse layer slot in the landscape shader; unit 1
           is the macro/normal atlas and unit 3 a detail mask, so swapping those turned
           the ground red. Unit 0 is the splat control map. */
        int fmt = (int)g_mtfmt[id].load();
        bool green = g_green[id].load();
        bool force = gmain && u == 0;
        bool terrall = terr && g_dterrall.load() && u == 2 && mx >= 128 &&
                       (fmt == 0x9274 || fmt == 0x9275 || fmt == 0x9278 || fmt == 0x9279);
        bool pswap = pcut && g_gatlas[id].load();
        if (!green && !force && !terrall && !pswap) continue;
        /* Ground splats are large; the field cards (wheat, grass tufts) are small. Keeping
           these apart is what stops a green character texture from being blanked. */
        /* v0.52c: the field cards are 256 px in the current build, so the field gate now
           includes 256. Ground splats are 512+, and character textures never bind to this
           program, so this stays card-only. */
        if (pswap) { /* the straw prepass: transparent tile, alphaClip drops the card */ }
        else if (terr) { if (!terrall && mx < 256) continue; }
        else if (fld) { if (mx > 256) continue; }
        /* card programs only ever draw vegetation on these units, so any green texture is
           a grass/leaf sheet and can be blanked regardless of size. */
        act((GLenum)(GL_TEXTURE0 + u));
        bnd(GL_TEXTURE_2D, tile);
        s.unit[s.n] = u; s.id[s.n] = id; s.n++;
        tl_bound[u] = tile;
    }
    if (s.n) {
        act((GLenum)(GL_TEXTURE0 + tl_unit));
        uint32_t a = g_avg[s.id[0]].load();
        if (terr) {
            int c = ++g_dgn_swap;
            if (c <= 40 || c % 2000 == 0)
                L("DSWAP prog=%u units=%d tex=%u %dx%d avg=%d,%d,%d\n", p, s.n, s.id[0],
                  (int)g_mtw[s.id[0]].load(), (int)g_mth[s.id[0]].load(),
                  (int)((a >> 16) & 255), (int)((a >> 8) & 255), (int)(a & 255));
        } else if ((cmain || gmain) && s.unit[0] == 0) {
            int c = ++g_fmain;
            if (c <= 40 || c % 4000 == 0)
                L("FMAIN prog=%u units=%d tex=%u %dx%d fmt=0x%x avg=%d,%d,%d\n", p, s.n,
                  s.id[0], (int)g_mtw[s.id[0]].load(), (int)g_mth[s.id[0]].load(),
                  (unsigned)g_mtfmt[s.id[0]].load(),
                  (int)((a >> 16) & 255), (int)((a >> 8) & 255), (int)(a & 255));
        } else if (pcut) {
            int c = ++g_fprep;
            if (c <= 40 || c % 4000 == 0)
                L("DPREP prog=%u units=%d tex=%u %dx%d fmt=0x%x avg=%d,%d,%d\n", p, s.n,
                  s.id[0], (int)g_mtw[s.id[0]].load(), (int)g_mth[s.id[0]].load(),
                  (unsigned)g_mtfmt[s.id[0]].load(),
                  (int)((a >> 16) & 255), (int)((a >> 8) & 255), (int)(a & 255));
        } else {
            int c = ++g_fhit;
            if (c <= 40 || c % 2000 == 0)
                L("FMATCH prog=%u rule=%s units=%d tex=%u %dx%d avg=%d,%d,%d\n", p,
                  fld ? "field" : (icontains(pnames_of(p), "_PosZOffset") ? "posz" : "grass"),
                  s.n, s.id[0],
                  (int)g_mtw[s.id[0]].load(), (int)g_mth[s.id[0]].load(),
                  (int)((a >> 16) & 255), (int)((a >> 8) & 255), (int)(a & 255));
        }
    } else if (fld) {
        /* One line per program: the field rule is armed but this draw bound no green card.
           In the lobby that is the operator body, which is exactly what must stay visible. */
        static GLuint mseen[32];
        static int mseen_n = 0;
        static std::mutex msm;
        bool fresh = false;
        { std::lock_guard<std::mutex> lk(msm);
          bool have = false;
          for (int i = 0; i < mseen_n; i++) if (mseen[i] == p) { have = true; break; }
          if (!have && mseen_n < 32) { mseen[mseen_n++] = p; fresh = true; } }
        if (fresh) { ++g_fmiss; L("FMISS prog=%u no green card bound (draw kept)\n", p); }
    }
}

static void dgreen_end(void) {
    DSwap &s = tl_dsw;
    if (!s.n) return;
    auto act = orig_or(o_act, "glActiveTexture", h_act);
    auto bnd = orig_or(o_bind, "glBindTexture", h_bind);
    if (act && bnd) {
        for (int i = 0; i < s.n; i++) {
            act((GLenum)(GL_TEXTURE0 + s.unit[i]));
            bnd(GL_TEXTURE_2D, s.id[i]);
            tl_bound[s.unit[i]] = s.id[i];
        }
        act((GLenum)(GL_TEXTURE0 + tl_unit));
    }
    s.n = 0;
}

static void (*o_de)(GLenum, GLsizei, GLenum, const void *) = nullptr;
static void h_de(GLenum m, GLsizei c, GLenum t, const void *i) {
    if (draw_probe("Elem", c, 1)) return;
    dgreen_begin();
    auto f = orig_or(o_de, "glDrawElements", h_de); if (f) f(m, c, t, i);
    dgreen_end();
}
static void (*o_da)(GLenum, GLint, GLsizei) = nullptr;
static void h_da(GLenum m, GLint first, GLsizei c) {
    if (draw_probe("Arr", c, 1)) return;
    dgreen_begin();
    auto f = orig_or(o_da, "glDrawArrays", h_da); if (f) f(m, first, c);
    dgreen_end();
}
static void (*o_dei)(GLenum, GLsizei, GLenum, const void *, GLsizei) = nullptr;
static void h_dei(GLenum m, GLsizei c, GLenum t, const void *i, GLsizei n) {
    if (draw_probe("ElemI", c, n)) return;
    dgreen_begin();
    auto f = orig_or(o_dei, "glDrawElementsInstanced", h_dei); if (f) f(m, c, t, i, n);
    dgreen_end();
}
static void (*o_dai)(GLenum, GLint, GLsizei, GLsizei) = nullptr;
static void h_dai(GLenum m, GLint first, GLsizei c, GLsizei n) {
    if (draw_probe("ArrI", c, n)) return;
    dgreen_begin();
    auto f = orig_or(o_dai, "glDrawArraysInstanced", h_dai); if (f) f(m, first, c, n);
    dgreen_end();
}
/* v0.55: the dry-straw cards survive every kill sweep of the four entry points above, so
   they must be submitted through one of the remaining GLES draw paths. Hook the whole
   family. Indirect and multi draws do not expose a vertex count here, so they probe as a
   single vertex; that is enough for kill.txt (mincount 0) and for the TINY/census logs.
   Texture blanking wraps them exactly like the normal draws. */
static void (*o_dre)(GLenum, GLuint, GLuint, GLsizei, GLenum, const void *) = nullptr;
static void h_dre(GLenum m, GLuint s, GLuint e, GLsizei c, GLenum t, const void *i) {
    if (draw_probe("Range", c, 1)) return;
    dgreen_begin();
    auto f = orig_or(o_dre, "glDrawRangeElements", h_dre); if (f) f(m, s, e, c, t, i);
    dgreen_end();
}
static void (*o_drev)(GLenum, GLuint, GLuint, GLsizei, GLenum, const void *, GLint) = nullptr;
static void h_drev(GLenum m, GLuint s, GLuint e, GLsizei c, GLenum t, const void *i, GLint bv) {
    if (draw_probe("RangeV", c, 1)) return;
    dgreen_begin();
    auto f = orig_or(o_drev, "glDrawRangeElementsBaseVertex", h_drev); if (f) f(m, s, e, c, t, i, bv);
    dgreen_end();
}
static void (*o_debv)(GLenum, GLsizei, GLenum, const void *, GLint) = nullptr;
static void h_debv(GLenum m, GLsizei c, GLenum t, const void *i, GLint bv) {
    if (draw_probe("ElemBV", c, 1)) return;
    dgreen_begin();
    auto f = orig_or(o_debv, "glDrawElementsBaseVertex", h_debv); if (f) f(m, c, t, i, bv);
    dgreen_end();
}
static void (*o_dai2)(GLenum, const void *) = nullptr;
static void h_dai2(GLenum m, const void *ind) {
    if (draw_probe("ArrInd", 1, 1)) return;
    dgreen_begin();
    auto f = orig_or(o_dai2, "glDrawArraysIndirect", h_dai2); if (f) f(m, ind);
    dgreen_end();
}
static void (*o_dei2)(GLenum, GLenum, const void *) = nullptr;
static void h_dei2(GLenum m, GLenum t, const void *ind) {
    if (draw_probe("ElemInd", 1, 1)) return;
    dgreen_begin();
    auto f = orig_or(o_dei2, "glDrawElementsIndirect", h_dei2); if (f) f(m, t, ind);
    dgreen_end();
}
static void (*o_mda)(GLenum, const GLint *, const GLsizei *, GLsizei) = nullptr;
static void h_mda(GLenum m, const GLint *first, const GLsizei *cnt, GLsizei dc) {
    if (draw_probe("MultiArr", 1, 1)) return;
    dgreen_begin();
    auto f = orig_or(o_mda, "glMultiDrawArrays", h_mda); if (f) f(m, first, cnt, dc);
    dgreen_end();
}
static void (*o_mde)(GLenum, const GLsizei *, GLenum, const void *const *, GLsizei) = nullptr;
static void h_mde(GLenum m, const GLsizei *cnt, GLenum t, const void *const *idx, GLsizei dc) {
    if (draw_probe("MultiElem", 1, 1)) return;
    dgreen_begin();
    auto f = orig_or(o_mde, "glMultiDrawElements", h_mde); if (f) f(m, cnt, t, idx, dc);
    dgreen_end();
}
static void (*o_mdev)(GLenum, const GLsizei *, GLenum, const void *const *, GLsizei, const GLint *) = nullptr;
static void h_mdev(GLenum m, const GLsizei *cnt, GLenum t, const void *const *idx, GLsizei dc, const GLint *bv) {
    if (draw_probe("MultiElemV", 1, 1)) return;
    dgreen_begin();
    auto f = orig_or(o_mdev, "glMultiDrawElementsBaseVertex", h_mdev); if (f) f(m, cnt, t, idx, dc, bv);
    dgreen_end();
}

/* ---------- Per-thread CPU usage (shows which threads were busy during a freeze) ---------- */
/* th.txt: 0 = off, 1 = on (default). Runs on the render thread; no extra thread is created. */
static std::atomic<int> g_th{1};
static int g_sched_mode = -1;              /* 1 = /proc schedstat (ns), 0 = /proc stat (ticks) */
struct Thr { pid_t tid; int fd; int64_t prev, cur, wprev, wcur; char name[20]; };
static std::vector<Thr> g_thr;             /* only accessed from the render thread */
static int g_nthr = 0;
static const size_t MAXT = 48;

/* ---------- CPU core logger (diagnostics only) ---------- */
/* core.txt: 0 = off, 1 = on (default). Requires fz.txt = 1 and th.txt = 1. */
static std::atomic<int> g_core{1};
static const int NC = 8;
static std::vector<std::pair<pid_t, int>> g_um;    /* UnityMain threads: tid and an open fd on /proc/self/task/<tid>/stat */
static int g_um_now = -1, g_um_prev = -1;
static int g_h_um[NC], g_h_rt[NC], g_h_fz[NC];
static int g_h_n = 0;

static int read_int_file(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char b[32];
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return -1;
    b[n] = 0;
    return atoi(b);
}

static int cpu_khz(int c) {
    char p[96];
    snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", c);
    return read_int_file(p);
}

/* Field 39 ("processor") of /proc/.../stat is the CPU the thread last ran on. */
static int core_of(int fd) {
    char b[640];
    ssize_t n = pread(fd, b, sizeof(b) - 1, 0);
    if (n <= 0) return -1;
    b[n] = 0;
    char *p = strrchr(b, ')');
    if (!p || !p[1]) return -1;
    p += 2;
    for (int i = 0; i < 36; i++) {
        p = strchr(p, ' ');
        if (!p) return -1;
        p++;
    }
    return atoi(p);
}

static void core_info() {
    char buf[480]; int len = snprintf(buf, sizeof buf, "CORES");
    for (int c = 0; c < NC && len < (int)sizeof(buf) - 60; c++) {
        char p[96], a[16], m[16];
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpu_capacity", c);
        int cap = read_int_file(p);
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
        int mx = read_int_file(p);
        if (cap >= 0) snprintf(a, sizeof a, "%d", cap); else strcpy(a, "n/a");
        if (mx >= 0) snprintf(m, sizeof m, "%d", mx); else strcpy(m, "n/a");
        len += snprintf(buf + len, sizeof(buf) - len, " cpu%d=cap:%s/max:%s", c, a, m);
    }
    L("%s\n", buf);
}

static void core_sample() {
    g_um_prev = g_um_now;
    int c = -1;
    for (auto &u : g_um) {
        if (u.second < 0) continue;
        int x = core_of(u.second);
        if (x >= 0) { c = x; break; }
    }
    g_um_now = c;
    int r = sched_getcpu();
    if (c >= 0 && c < NC) g_h_um[c]++;
    if (r >= 0 && r < NC) g_h_rt[r]++;
    g_h_n++;
}

static void core_freeze(long long frame, float ms, double t_s) {
    int c = g_um_now;
    if (c >= 0 && c < NC) g_h_fz[c]++;
    L("CORE t=%.2f f=%lld ms=%.0f um=%d prev=%d um_khz=%d rt=%d\n",
      t_s, frame, ms, c, g_um_prev, c >= 0 ? cpu_khz(c) : -1, sched_getcpu());
}

static int put_arr(char *b, size_t cap, const int *a) {
    int len = 0;
    for (int i = 0; i < NC; i++)
        len += snprintf(b + len, cap - len, "%s%d", i ? "," : "", a[i]);
    return len;
}

static void core_hist(double t_s) {
    if (g_h_n <= 0) return;
    char buf[300]; int len = snprintf(buf, sizeof buf, "CH t=%.1f n=%d um=", t_s, g_h_n);
    len += put_arr(buf + len, sizeof(buf) - len, g_h_um);
    len += snprintf(buf + len, sizeof(buf) - len, " rt=");
    len += put_arr(buf + len, sizeof(buf) - len, g_h_rt);
    len += snprintf(buf + len, sizeof(buf) - len, " umfz=");
    put_arr(buf + len, sizeof(buf) - len, g_h_fz);
    L("%s\n", buf);
    memset(g_h_um, 0, sizeof g_h_um);
    memset(g_h_rt, 0, sizeof g_h_rt);
    memset(g_h_fz, 0, sizeof g_h_fz);
    g_h_n = 0;
}

static bool read_cpu(int fd, int64_t &run, int64_t &wait) {
    char b[256];
    ssize_t n = pread(fd, b, sizeof(b) - 1, 0);
    if (n <= 0) return false;
    b[n] = 0;
    if (g_sched_mode == 1) {
        char *e = nullptr;
        run = strtoll(b, &e, 10);
        wait = (e && *e) ? strtoll(e, &e, 10) : 0;
        return true;
    }
    char *p = strrchr(b, ')');
    if (!p) return false;
    unsigned long ut = 0, st = 0;
    if (sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &ut, &st) != 2) return false;
    run = (int64_t)(ut + st) * 10000000LL;
    wait = 0;
    return true;
}

static void th_init() {
    char path[64];
    snprintf(path, sizeof path, "/proc/self/task/%d/schedstat", (int)getpid());
    g_sched_mode = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        g_sched_mode = 1;
        int64_t r = 0, w = 0;
        if (!read_cpu(fd, r, w) || r <= 0) g_sched_mode = 0;
        close(fd);
    }
    L("THR mode=%s\n", g_sched_mode == 1 ? "schedstat" : "stat");
    if (g_core.load()) core_info();
}

static void th_rescan() {
    for (auto &t : g_thr) if (t.fd >= 0) close(t.fd);
    g_thr.clear();
    for (auto &u : g_um) if (u.second >= 0) close(u.second);
    g_um.clear();
    auto d = opendir("/proc/self/task");
    if (!d) return;
    std::vector<Thr> all;
    while (dirent *e = readdir(d)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        pid_t tid = (pid_t)atoi(e->d_name);
        char path[64];
        snprintf(path, sizeof path, "/proc/self/task/%d/%s", (int)tid, g_sched_mode == 1 ? "schedstat" : "stat");
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        Thr t; memset(&t, 0, sizeof t);
        t.tid = tid; t.fd = fd;
        if (!read_cpu(fd, t.cur, t.wcur)) { close(fd); continue; }
        t.prev = t.cur; t.wprev = t.wcur;
        snprintf(path, sizeof path, "/proc/self/task/%d/comm", (int)tid);
        int cf = open(path, O_RDONLY | O_CLOEXEC);
        ssize_t n = 0;
        if (cf >= 0) { n = read(cf, t.name, 15); close(cf); }
        if (n > 0) {
            t.name[n] = 0;
            for (char *c = t.name; *c; c++) if (*c == '\n' || *c == ' ') *c = (*c == '\n') ? 0 : '_';
        } else strcpy(t.name, "?");
        all.push_back(t);
    }
    closedir(d);
    if (g_core.load()) {
        for (auto &a : all) {
            if (strcmp(a.name, "UnityMain") != 0 || g_um.size() >= 2) continue;
            char sp[64];
            snprintf(sp, sizeof sp, "/proc/self/task/%d/stat", (int)a.tid);
            int sf = open(sp, O_RDONLY | O_CLOEXEC);
            if (sf >= 0) g_um.push_back({a.tid, sf});
        }
    }
    g_nthr = (int)all.size();
    std::sort(all.begin(), all.end(), [](const Thr &a, const Thr &b) { return a.cur > b.cur; });
    pid_t me = getpid(), rt = g_rt.load();
    for (size_t i = 0; i < all.size(); i++) {
        if (i < MAXT || all[i].tid == me || all[i].tid == rt) g_thr.push_back(all[i]);
        else close(all[i].fd);
    }
}

static void th_snapshot() {
    for (auto &x : g_thr) {
        if (x.fd < 0) continue;
        x.prev = x.cur; x.wprev = x.wcur;
        if (!read_cpu(x.fd, x.cur, x.wcur)) { close(x.fd); x.fd = -1; x.cur = x.prev; x.wcur = x.wprev; }
    }
}

static void th_log(long long frame, float ms, double t_s) {
    pid_t me = getpid(), rt = g_rt.load();
    std::vector<std::pair<int64_t, size_t>> v;
    double sum = 0, rwait = 0;
    for (size_t i = 0; i < g_thr.size(); i++) {
        int64_t dl = g_thr[i].cur - g_thr[i].prev;
        if (dl < 0) dl = 0;
        sum += dl / 1e6;
        if (g_thr[i].tid == rt) rwait = (g_thr[i].wcur - g_thr[i].wprev) / 1e6;
        if (dl >= 3000000LL) v.push_back({dl, i});
    }
    std::sort(v.begin(), v.end(), [](const std::pair<int64_t, size_t> &a, const std::pair<int64_t, size_t> &b) { return a.first > b.first; });
    char buf[420]; int len = 0;
    len += snprintf(buf + len, sizeof(buf) - len, "THR t=%.2f f=%lld ms=%.0f sum=%.0f rwait=%.0f nthr=%d |", t_s, frame, ms, sum, rwait, g_nthr);
    for (size_t k = 0; k < v.size() && k < 6 && len < (int)sizeof(buf) - 40; k++) {
        const Thr &x = g_thr[v[k].second];
        len += snprintf(buf + len, sizeof(buf) - len, " %s%s=%.0f", x.name,
                        x.tid == rt ? "*" : (x.tid == me ? "!" : ""), v[k].first / 1e6);
    }
    L("%s\n", buf);
}

static inline double tv_ms(const timeval &a) { return a.tv_sec * 1000.0 + a.tv_usec / 1000.0; }

static void log_gl_info() {
    typedef const GLubyte *(*gs_t)(GLenum);
    gs_t gs = (gs_t)dlsym(RTLD_DEFAULT, "glGetString");
    if (!gs) { void *h = dlopen("libGLESv3.so", RTLD_NOW); if (h) gs = (gs_t)dlsym(h, "glGetString"); }
    if (!gs) { L("GLINFO glGetString n/a\n"); return; }
    const char *r = (const char *)gs(GL_RENDERER), *v = (const char *)gs(GL_VERSION), *e = (const char *)gs(GL_EXTENSIONS);
    L("GLINFO renderer=%s version=%s\n", r ? r : "?", v ? v : "?");
    L("GLINFO ext lod_bias=%d aniso=%d\n", (e && strstr(e, "lod_bias")) ? 1 : 0, (e && strstr(e, "anisotropic")) ? 1 : 0);
}

static void mark_scale_progress(int frames);
/* v0.40 live FPS cap: fps.txt is looked at about once per second on the render thread (a stat() call), and
   a changed file is read again, so the cap can be changed while the game is running. */
static void live_fps_poll(int64_t t) {
    static int64_t next = 0;
    static dev_t last_dev = 0; static ino_t last_ino = 0; static int64_t last_mt = -1; static off_t last_sz = -1;
    if (t < next) return;
    next = t + 1000000000LL;
    struct stat sb;
    if (stat(FPSF, &sb) != 0) return;
    int64_t mt = (int64_t)sb.st_mtim.tv_sec * 1000000000LL + sb.st_mtim.tv_nsec;
    if (last_mt < 0) { last_dev = sb.st_dev; last_ino = sb.st_ino; last_mt = mt; last_sz = sb.st_size; return; }   /* first look: the value was read at launch */
    if (mt == last_mt && sb.st_ino == last_ino && sb.st_dev == last_dev && sb.st_size == last_sz) return;
    last_dev = sb.st_dev; last_ino = sb.st_ino; last_mt = mt; last_sz = sb.st_size;
    int v = -1;
    FILE *f = fopen(FPSF, "r");
    if (!f) return;
    if (fscanf(f, "%d", &v) != 1) v = -1;
    fclose(f);
    if (v < 0) return;                                  /* half-written or garbage: keep the current cap */
    int nv = (v >= 20 && v <= 120) ? v : 0;
    if (nv != g_fps.load()) {
        L("LIVEFPS cap %d -> %d (fps.txt changed while the game runs)\n", g_fps.load(), nv);
        g_fps = nv;
    }
    st_seti("live_fps", nv);
}
static EGLBoolean (*o_swap)(EGLDisplay, EGLSurface) = nullptr;
static EGLBoolean h_swap(EGLDisplay d, EGLSurface s) {
    int64_t t_pre = now_ns();
    auto f_swap = orig_or(o_swap, "eglSwapBuffers", h_swap);
    EGLBoolean r = f_swap ? f_swap(d, s) : EGL_FALSE;
    int64_t t_post = now_ns();

    pid_t tid = (pid_t)syscall(SYS_gettid);
    pid_t exp = 0;
    g_rt.compare_exchange_strong(exp, tid);
    if (g_rt.load() != tid) return r;       /* not the render thread: nothing to do */

    static int64_t last = 0;                /* time of previous frame (after cap) */
    static int64_t deadline = 0;            /* when the current frame should finish */
    static int64_t win_start = 0;
    static std::vector<float> ft;           /* frame times (ms) in a 5-second window */
    static int64_t frame_no = 0;
    static int win_fz = 0;                  /* freeze count in the stats window */
    static int fz_logged = 0;               /* cap on FREEZE log lines per session */
    static rusage ru_last;
    static bool ru_ok = false;
    static int64_t next_scan = 0;

    int64_t t = t_post;
    if (g_t0.load() == 0) g_t0 = t;
    frame_no++;
    revisit_pending();
    if (frame_no == 1) { L("GFX api=gles (eglSwapBuffers seen)\n"); st_set("gfx", (g_forcegl.load() && g_vk_blocked.load()) ? "gles_forced" : "gles"); st_set("stage", "gfx"); }
    if (frame_no == 20 && g_scale_marked.load()) mark_scale_progress(20);
    if (frame_no == 120 && g_scale_marked.load()) { unlink(SCRASHF); L("scale ok: crash marker cleared after 120 frames\n"); }
    if (frame_no == 120) maps_report("frame120");
    if (frame_no == 30) log_gl_info();

    /* FPS cap: sleep the remaining time so frame intervals stay even */
    live_fps_poll(t);
    int cap = g_fps.load();
    if (cap > 0) {
        int64_t iv = 1000000000LL / cap;
        if (deadline == 0) deadline = t;
        deadline += iv;
        if (t > deadline + iv) deadline = t;          /* fell far behind: reset deadline */
        else if (t < deadline) {
            timespec ts;
            ts.tv_sec = deadline / 1000000000LL;
            ts.tv_nsec = deadline % 1000000000LL;
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
            t = now_ns();
        }
    }

    float ms = 0.f;
    if (last != 0) {
        ms = (float)((t - last) / 1e6);
        if (ms < 1000.f) ft.push_back(ms);           /* ignore loading pauses in the statistics */
    }
    last = t;
    if (win_start == 0) win_start = t;

    /* Freeze logger: read and reset counters each frame */
    if (g_fz.load()) {
        rusage ru; bool ok = (getrusage(RUSAGE_THREAD, &ru) == 0);
        bool th_on = g_th.load() != 0;
        if (th_on && g_sched_mode < 0) th_init();
        if (th_on && g_thr.empty()) th_rescan();
        if (th_on) th_snapshot();
        if (th_on && g_core.load()) core_sample();
        int cc[2][K_N]; int64_t cn[2][K_N];
        for (int i = 0; i < 2; i++)
            for (int k = 0; k < K_N; k++) { cc[i][k] = c_cnt[i][k].exchange(0); cn[i][k] = c_ns[i][k].exchange(0); }
        if (last != 0 && ms >= 100.f) {
            win_fz++;
            if (fz_logged < 400) {
                fz_logged++;
                double cpu = 0, vcs = 0, ics = 0, minf = 0, majf = 0;
                if (ok && ru_ok) {
                    cpu = tv_ms(ru.ru_utime) + tv_ms(ru.ru_stime) - tv_ms(ru_last.ru_utime) - tv_ms(ru_last.ru_stime);
                    vcs = (double)(ru.ru_nvcsw - ru_last.ru_nvcsw);
                    ics = (double)(ru.ru_nivcsw - ru_last.ru_nivcsw);
                    minf = (double)(ru.ru_minflt - ru_last.ru_minflt);
                    majf = (double)(ru.ru_majflt - ru_last.ru_majflt);
                }
                L("FREEZE t=%.2f f=%lld ms=%.0f swap=%.0f cpu=%.0f vcs=%.0f ics=%.0f minf=%.0f majf=%.0f"
                  " | rt comp=%d/%.0f link=%d/%.0f pbin=%d/%.0f buf=%d/%.0f tex=%d/%.0f"
                  " | bg comp=%d/%.0f link=%d/%.0f pbin=%d/%.0f buf=%d/%.0f tex=%d/%.0f\n",
                  (t - g_t0.load()) / 1e9, (long long)frame_no, ms, (t_post - t_pre) / 1e6, cpu, vcs, ics, minf, majf,
                  cc[0][K_COMP], cn[0][K_COMP] / 1e6, cc[0][K_LINK], cn[0][K_LINK] / 1e6,
                  cc[0][K_PBIN], cn[0][K_PBIN] / 1e6, cc[0][K_BUF], cn[0][K_BUF] / 1e6,
                  cc[0][K_TEX], cn[0][K_TEX] / 1e6,
                  cc[1][K_COMP], cn[1][K_COMP] / 1e6, cc[1][K_LINK], cn[1][K_LINK] / 1e6,
                  cc[1][K_PBIN], cn[1][K_PBIN] / 1e6, cc[1][K_BUF], cn[1][K_BUF] / 1e6,
                  cc[1][K_TEX], cn[1][K_TEX] / 1e6);
                if (th_on) th_log((long long)frame_no, ms, (t - g_t0.load()) / 1e9);
                if (th_on && g_core.load()) core_freeze((long long)frame_no, ms, (t - g_t0.load()) / 1e9);
            }
        }
        if (ok) { ru_last = ru; ru_ok = true; }
        if (th_on && t >= next_scan) { th_rescan(); next_scan = t + 5000000000LL; }
    }

    if (t - win_start >= 5000000000LL && ft.size() >= 10) {
        std::sort(ft.begin(), ft.end());
        double sum = 0; for (float v : ft) sum += v;
        size_t n = ft.size();
        float p50 = ft[n / 2], p99 = ft[std::min(n - 1, (size_t)(n * 0.99))], mx = ft[n - 1];
        size_t s33 = 0, s50 = 0;
        for (float v : ft) { if (v > 33.4f) s33++; if (v > 50.f) s50++; }
        L("FT fps=%.1f avg=%.1fms p50=%.1f p99=%.1f max=%.1f >33ms=%zu >50ms=%zu n=%zu cap=%d bias=%d scale=%d t=%.1f fz=%d\n",
          1000.0 * n / sum, sum / n, p50, p99, mx, s33, s50, n, cap, g_bias.load(), g_scale.load(),
          (t - g_t0.load()) / 1e9, win_fz);
        if (g_near.load()) L("NEAR flagged=%d forced=%d smp=%d\n", g_flagged.load(), g_forced.load(), g_smp.load());
        {
            static int64_t last_gd = 0;
            if (g_gdirty.load() && t - last_gd >= 20000000000LL) { last_gd = t; grp_dump((t - g_t0.load()) / 1e9); }
        }
        if (g_fz.load() && g_th.load() && g_core.load()) core_hist((t - g_t0.load()) / 1e9);
        ft.clear();
        win_fz = 0;
        win_start = t;
    }
    return r;
}

/* ---------- Render scale (shrinks the window buffer) ----------
   v0.29: the native size is learned from the real window (ANativeWindow_getWidth/Height), never guessed.
   Calls with a 0 width/height ("keep native size") and portrait probes are passed through untouched.
   A marker file (scale_crash.txt) is written before scaling and removed after 120 rendered frames;
   if it is still there at the next launch, render scale is switched off so it can never boot-loop. */
static std::atomic<int> g_fullw{0}, g_fullh{0};   /* native landscape size, 0 = not learned yet */
static std::atomic<int> g_ovw{0}, g_ovh{0};       /* the last buffer size WE set: seeing it again must never be shrunk a second time */
static std::atomic<int> g_sbgn{0};
/* Scale a w x h pair together so the aspect ratio is kept. The shorter side never goes below 270 px
   (tiny buffers crash some drivers) unless the original is already smaller; then the longer side follows
   the same factor instead of being clamped on its own (which used to stretch the picture at low percentages).
   Returns false (and leaves the outputs alone) for sizes that make no sense, so the caller passes the
   original request through untouched. */
static bool scaled_pair(int w, int h, int s, int *ow, int *oh) {
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || s < 20 || s > 99) return false;
    int64_t m = std::min(w, h);
    int64_t tgt = m * s / 100;
    int64_t floor_ = m < 270 ? m : 270;
    if (tgt < floor_) tgt = floor_;
    int nw = (int)((int64_t)w * tgt / m), nh = (int)((int64_t)h * tgt / m);
    nw &= ~1; nh &= ~1;                                    /* keep both even */
    if (nw < 2) nw = 2;
    if (nh < 2) nh = 2;
    if (nw > w) nw = w & ~1;
    if (nh > h) nh = h & ~1;
    *ow = nw; *oh = nh;
    return true;
}

static void learn_full_wh(int w, int h) {
    if (w <= 0 || h <= 0 || w < h || w > 8192) return;
    if (w == g_ovw.load() && h == g_ovh.load()) return;      /* our own scaled size is never "native" */
    if (w > g_fullw.load()) {
        g_fullw = w; g_fullh = h;
        FILE *f = fopen(FULLF, "w");
        if (f) { fprintf(f, "%d %d\n", w, h); fclose(f); }
    }
}
static void learn_full(ANativeWindow *nwin) {
    if (!nwin) return;
    learn_full_wh(ANativeWindow_getWidth(nwin), ANativeWindow_getHeight(nwin));
}
static void mark_scale_progress(int frames) {
    FILE *f = fopen(SCRASHF, "w");
    if (f) { fprintf(f, "%d %d\n", g_scale.load(), frames); fclose(f); }
}

static void mark_scale_in_use() {
    if (g_scale_marked.exchange(1)) return;
    FILE *f = fopen(SCRASHF, "w");
    if (f) { fprintf(f, "%d\n", g_scale.load()); fclose(f); }     /* the scale that was active, for the next launch's message */
}

static EGLSurface (*o_cws)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *) = nullptr;
static EGLSurface h_cws(EGLDisplay d, EGLConfig c, EGLNativeWindowType win, const EGLint *at) {
    { static std::atomic<int> first{0}; if (!first.exchange(1)) st_set("first_cws", "1"); }
    int s = g_scale.load();
    ANativeWindow *nwin = (ANativeWindow *)win;
    if (s > 0 && nwin) {
        int w = ANativeWindow_getWidth(nwin), h = ANativeWindow_getHeight(nwin);
        if (w > 0 && h > 0) {
            if (w < h) {
                L("SURFACE portrait %dx%d: skip\n", w, h);
            } else if (w == g_ovw.load() && h == g_ovh.load()) {
                L("SURFACE cur=%dx%d is already our scaled size: not shrunk again\n", w, h);
            } else {
                learn_full(nwin);
                int fw = g_fullw.load(), fh = g_fullh.load();
                if (fw > 0 && fh > 0) {
                    int nw = 0, nh = 0;
                    if (scaled_pair(fw, fh, s, &nw, &nh) && (nw >= w || nh >= h)) {
                        /* v0.38: the window is already as small as (or smaller than) the target, for example because another
                           module/the system shrank it. Never make it smaller: that was the 1600x720 -> 880x396 -> 600x270 chain. */
                        L("SURFACE cur=%dx%d full=%dx%d target=%dx%d: window already that small, left alone\n", w, h, fw, fh, nw, nh);
                    } else if (scaled_pair(fw, fh, s, &nw, &nh)) {
                        int fmt = ANativeWindow_getFormat(nwin);
                        if (fmt < 0) fmt = 0;           /* keep the window's current format */
                        mark_scale_in_use();
                        g_ovw = nw; g_ovh = nh;
                        int r = ANativeWindow_setBuffersGeometry(nwin, nw, nh, fmt);
                        L("SURFACE cur=%dx%d full=%dx%d -> %dx%d fmt=%d r=%d\n", w, h, fw, fh, nw, nh, fmt, r);
                    } else L("SURFACE %dx%d (full %dx%d): scale skipped (size out of range)\n", w, h, fw, fh);
                }
            }
        }
    }
    if (s == 0 && nwin) {
        static std::atomic<int> wn{0};
        if (wn++ < 10) L("WINSIZE cws cur=%dx%d (render scale off, window untouched)\n", ANativeWindow_getWidth(nwin), ANativeWindow_getHeight(nwin));
    }
    auto f_cws = orig_or(o_cws, "eglCreateWindowSurface", h_cws);
    return f_cws ? f_cws(d, c, win, at) : EGL_NO_SURFACE;
}

static int32_t (*o_sbg)(ANativeWindow *, int32_t, int32_t, int32_t) = nullptr;
static int32_t h_sbg(ANativeWindow *w, int32_t ww, int32_t hh, int32_t f) {
    int s = g_scale.load();
    int n = ++g_sbgn;
    if (n == 1) st_set("first_sbg", "1");
    if (n <= 20) L("SBG call %dx%d fmt=%d cur=%dx%d\n", ww, hh, f, w ? ANativeWindow_getWidth(w) : 0, w ? ANativeWindow_getHeight(w) : 0);
    if (w && ww >= hh && ww >= 640 && hh >= 360) learn_full_wh(ww, hh);   /* what Unity asks for is the real native size */
    if (s > 0 && w) {
        if (ww == 0 || hh == 0) {
            learn_full(w);                          /* "keep native size": never override, just learn it */
        } else if (ww >= hh && ww >= 640 && hh >= 360) {
            /* Scale whatever landscape size Unity asks for (1600x720, 1280x720, ...). Scaling the request keeps
               its aspect ratio and cannot compound, because the request comes from Unity, not from us. */
            int nw = 0, nh = 0;
            if (scaled_pair(ww, hh, s, &nw, &nh)) {
                g_ovw = nw; g_ovh = nh;
                ww = nw; hh = nh;
                mark_scale_in_use();
                if (n <= 20) L("SBG overridden -> %dx%d\n", ww, hh);
            } else if (n <= 20) L("SBG %dx%d: scale skipped (size out of range)\n", ww, hh);
        }
    }
    auto ob = (o_sbg && o_sbg != h_sbg) ? o_sbg : nullptr;
    return ob ? ob(w, ww, hh, f) : ANativeWindow_setBuffersGeometry(w, ww, hh, f);
}

/* Box Loot spoof handlers (defined below, after h_egl). */
static const GLubyte *h_glGetString(GLenum);
static void h_glGetIntegerv(GLenum, GLint *);
static FILE *h_fopen(const char *, const char *);
static int h_prop_get(const char *, char *);
static void *h_prop_find(const char *);
static long h_sysconf(int);
static const GLubyte *(*o_glGetString)(GLenum);
static void (*o_glGetIntegerv)(GLenum, GLint *);
static FILE *(*real_fopen)(const char *, const char *);
static int (*o_prop_get)(const char *, char *);
static void *(*o_prop_find)(const char *);
static long (*o_sysconf)(int);

static void *wrap(const char *n, void *r) {
    if (!n || !r) return r;
    if (n[0] == 'v' && n[1] == 'k' && n[2] >= 'A' && n[2] <= 'Z' && g_forcegl.load()) {
        /* v0.41 Force OpenGL ES: libunity must not find any Vulkan entry point, so Unity cannot create a
           Vulkan device and falls back to its next graphics API (GLES). Idea and method: the contributors' v0.39.1. */
        int c = ++g_vk_blocked;
        if (c == 1) { st_set("gfx", "gles_forced"); L("FORCEGL blocked Vulkan symbol %s (Unity should fall back to OpenGL ES)\n", n); }
        st_seti("vk_blocked", c);
        return nullptr;
    }
    if (n[0] == 'v' && n[1] == 'k') {          /* Vulkan entry point requested by libunity */
        static std::atomic<int> vk_once{0};
        if (!vk_once.exchange(1)) {
            st_set("gfx", "vulkan");
            L("GFX vk-symbol %s requested\n", n);
            L("GFX api=vulkan (detected) - texture effects, fps cap and render scale are NOT supported on Vulkan in %s; use GLES (disable modules that force Vulkan, e.g. core-vulkan)\n", VERSION);
        }
        return r;
    }
    /* v0.37: never keep our own hook as the "original" (another injector may hand our pointer back to us),
       and hand an already-wrapped pointer back untouched, so the chain can never loop. */
#define WRAP_ONE(NAME, O, H) if (!strcmp(n, NAME)) { if (r == (void *)(H)) return r; if (!(O)) (O) = (decltype(O))r; return (void *)(H); }
    if (!strcmp(n, "glTexParameteri")) { if (r == (void *)h_tp) return r; if (!real_tp) real_tp = (decltype(real_tp))r; return (g_near.load() || g_style.load() || g_flat.load() || g_testtex.load() || g_nogrss.load() || g_nosmk.load()) ? (void *)h_tp : r; }
    if (!strcmp(n, "glTexParameterf")) { if (r == (void *)h_tpf) return r; if (!o_tpf) o_tpf = (decltype(o_tpf))r; return (g_style.load() || g_flat.load() || g_testtex.load()) ? (void *)h_tpf : r; }
    if (g_near.load() || g_style.load() || g_flat.load() || g_testtex.load() || g_nogrss.load() || g_nosmk.load()) {
        WRAP_ONE("glActiveTexture", o_act, h_act)
        WRAP_ONE("glBindTexture", o_bind, h_bind)
        WRAP_ONE("glDeleteTextures", o_del, h_del)
        WRAP_ONE("glSamplerParameteri", o_smp, h_smp)
    }
    WRAP_ONE("glTexStorage2D", o_st, h_st)
    /* Box Loot: also route the spoof through dlsym/eglGetProcAddress so Unity
       cannot bypass it by resolving entry points dynamically. */
    if (!strcmp(n, "glGetString")) { if (r == (void *)h_glGetString) return r; if (!o_glGetString) o_glGetString = (const GLubyte *(*)(GLenum))r; return (void *)h_glGetString; }
    if (!strcmp(n, "glGetIntegerv")) { if (r == (void *)h_glGetIntegerv) return r; if (!o_glGetIntegerv) o_glGetIntegerv = (void (*)(GLenum, GLint *))r; return (void *)h_glGetIntegerv; }
    if (!strcmp(n, "fopen")) { if (r == (void *)h_fopen) return r; if (!real_fopen) real_fopen = (FILE *(*)(const char *, const char *))r; return (void *)h_fopen; }
    WRAP_ONE("__system_property_get", o_prop_get, h_prop_get)
    WRAP_ONE("__system_property_find", o_prop_find, h_prop_find)
    WRAP_ONE("sysconf", o_sysconf, h_sysconf)
    /* glGetString and fopen need explicit function-pointer casts here; the NDK's
       GL_APICALL/_Nullable annotations make decltype/void* casts a compile error. */
    WRAP_ONE("eglSwapBuffers", o_swap, h_swap)
    WRAP_ONE("eglCreateWindowSurface", o_cws, h_cws)
    WRAP_ONE("ANativeWindow_setBuffersGeometry", o_sbg, h_sbg)
    /* No Grass needs the compressed upload path even when the freeze logger is off,
       because Unity may resolve GL entry points through eglGetProcAddress / dlsym. */
    if (g_fz.load() || g_nogrss.load())
        WRAP_ONE("glCompressedTexImage2D", o_cti2, h_cti2)
    /* v0.45: draw probe / grass draw skipping only exists for No Grass. */
    if (g_nogrss.load()) {
        WRAP_ONE("glDrawElements", o_de, h_de)
        WRAP_ONE("glDrawArrays", o_da, h_da)
        WRAP_ONE("glDrawElementsInstanced", o_dei, h_dei)
        WRAP_ONE("glDrawArraysInstanced", o_dai, h_dai)
        WRAP_ONE("glDrawRangeElements", o_dre, h_dre)
        WRAP_ONE("glDrawRangeElementsBaseVertex", o_drev, h_drev)
        WRAP_ONE("glDrawElementsBaseVertex", o_debv, h_debv)
        WRAP_ONE("glDrawArraysIndirect", o_dai2, h_dai2)
        WRAP_ONE("glDrawElementsIndirect", o_dei2, h_dei2)
        WRAP_ONE("glMultiDrawArrays", o_mda, h_mda)
        WRAP_ONE("glMultiDrawElements", o_mde, h_mde)
        WRAP_ONE("glMultiDrawElementsBaseVertex", o_mdev, h_mdev)
        WRAP_ONE("glCompressedTexSubImage2D", o_ctsi2, h_ctsi2)
        WRAP_ONE("glUseProgram", o_up, h_up)
        /* v0.47: link/binary hooks let No Grass read each program's uniform names. */
        WRAP_ONE("glLinkProgram", o_link, h_link)
        WRAP_ONE("glProgramBinary", o_pbin, h_pbin)
        /* v0.52: recycled program ids must not reuse a stale uniform list. */
        WRAP_ONE("glDeleteProgram", o_dp, h_dp)
    }
    if (g_fz.load()) {
        WRAP_ONE("glCompileShader", o_comp, h_comp)
        WRAP_ONE("glLinkProgram", o_link, h_link)
        WRAP_ONE("glProgramBinary", o_pbin, h_pbin)
        WRAP_ONE("glBufferData", o_buf, h_buf)
        WRAP_ONE("glTexImage2D", o_ti2, h_ti2)
        WRAP_ONE("glTexSubImage2D", o_tsi2, h_tsi2)
        WRAP_ONE("glCompressedTexSubImage2D", o_ctsi2, h_ctsi2)
        WRAP_ONE("glTexStorage3D", o_ts3, h_ts3)
    }
#undef WRAP_ONE
    return r;
}

static void *(*o_dlsym)(void *, const char *) = nullptr;
static void *h_dlsym(void *h, const char *n) {
    void *r = (o_dlsym && o_dlsym != h_dlsym) ? o_dlsym(h, n) : dlsym(h, n);   /* v0.37: was an unguarded call through o_dlsym */
    return wrap(n, r);
}
static void *(*o_egl)(const char *) = nullptr;
static void *h_egl(const char *n) {
    auto f = orig_or(o_egl, "eglGetProcAddress", h_egl);   /* v0.37: was an unguarded call through o_egl */
    void *r = f ? f(n) : nullptr;
    return wrap(n, r);
}

/* ---------- Box Loot spoof (baked, always on, no config files) ----------
   Reports PowerVR Rogue GE8320 and 2 GB RAM via /proc/meminfo so CODM takes its
   low-memory box-loot path on Adreno/Mali devices too. GL_GPU_MEM_INFO is left
   alone so view distance stays normal. No PVRTC extension is advertised, so
   textures stay ETC2/ASTC and the flat / no-grass rules keep working. */
static std::atomic<int> g_boxloot{1};

static const GLubyte *h_glGetString(GLenum name) {
    auto f = orig_or(o_glGetString, "glGetString", h_glGetString);
    if (!g_boxloot.load()) return f ? f(name) : nullptr;
    if (name == GL_RENDERER) return (const GLubyte *)"PowerVR Rogue GE8320";
    if (name == GL_VENDOR)   return (const GLubyte *)"Imagination Technologies";
    return f ? f(name) : nullptr;
}

static void h_glGetIntegerv(GLenum p, GLint *v) {
    auto f = orig_or(o_glGetIntegerv, "glGetIntegerv", h_glGetIntegerv);
    if (f) f(p, v);
}

static FILE *h_fopen(const char *path, const char *mode) {
    if (g_boxloot.load() && path && !strcmp(path, "/proc/meminfo")) {
        FILE *t = tmpfile();
        if (t) {
            fputs("MemTotal:        2097152 kB\nMemFree:         1048576 kB\nMemAvailable:    1572864 kB\n", t);
            rewind(t);
            static std::atomic<int> once{0};
            if (!once.exchange(1)) L("SPOOF /proc/meminfo 2GB\n");
            return t;
        }
    }
    auto f = orig_or(real_fopen, "fopen", h_fopen);
    return f ? f(path, mode) : nullptr;
}

/* Device identity spoof for libunity only. Honor X9b and similar Adreno/Mali
   phones report their real model/hardware through system properties, so the
   GPU-name spoof alone does not select the low-memory box-loot path. */
static const char *spoofed_prop(const char *name) {
    if (!name || !g_boxloot.load()) return nullptr;
    if (!strcmp(name, "ro.hardware"))       return "mt6761";
    if (!strcmp(name, "ro.board.platform")) return "mt6761";
    if (!strcmp(name, "ro.product.board"))  return "mt6761";
    if (!strcmp(name, "ro.product.model"))  return "Moto E20";
    if (!strcmp(name, "ro.product.device")) return "e20";
    return nullptr;
}
static int h_prop_get(const char *name, char *value) {
    const char *sv = spoofed_prop(name);
    if (sv && value) { strcpy(value, sv); return (int)strlen(sv); }
    auto f = orig_or(o_prop_get, "__system_property_get", h_prop_get);
    return f ? f(name, value) : 0;
}
static void *h_prop_find(const char *name) {
    if (spoofed_prop(name)) return nullptr;
    auto f = orig_or(o_prop_find, "__system_property_find", h_prop_find);
    return f ? f(name) : nullptr;
}
static long h_sysconf(int name) {
    if (g_boxloot.load() && name == _SC_PHYS_PAGES) return (2LL * 1024 * 1024 * 1024) / 4096;
    auto f = orig_or(o_sysconf, "sysconf", h_sysconf);
    return f ? f(name) : -1;
}

/* ---------- Force OpenGL ES (v0.41) ----------
   Unity tries Vulkan first when the game lists it, and only falls back to GLES when the Vulkan loader or
   device creation fails. With forcegl.txt=1, libunity is told that libvulkan does not exist: dlopen of it
   fails here, and every vk* symbol lookup (dlsym / eglGetProcAddress, see wrap()) returns null. Only
   libunity's own imports are changed; the rest of the system keeps using Vulkan normally.
   This is NOT Vulkan support: no texture hooks are installed for Vulkan. */
static bool is_vulkan_lib(const char *path) {
    if (!path) return false;
    const char *b = strrchr(path, '/');
    b = b ? b + 1 : path;
    return strncmp(b, "libvulkan", 9) == 0;      /* libvulkan.so, libvulkan_*.so, libvulkan.adreno.so ... */
}
static void forcegl_note(const char *path) {
    int c = ++g_vk_blocked;
    st_seti("vk_blocked", c);
    static std::atomic<int> once{0};
    if (!once.exchange(1)) { st_set("gfx", "gles_forced"); L("FORCEGL refused to load %s for libunity (Unity should fall back to OpenGL ES)\n", path); }
}
static void *(*o_dlopen_u)(const char *, int) = nullptr;
static void *h_dlopen_u(const char *path, int flags) {
    if (g_forcegl.load() && is_vulkan_lib(path)) { forcegl_note(path); return nullptr; }
    return (o_dlopen_u && o_dlopen_u != h_dlopen_u) ? o_dlopen_u(path, flags) : dlopen(path, flags);
}
static void *(*o_adle_u)(const char *, int, const android_dlextinfo *) = nullptr;
static void *h_adle_u(const char *path, int flags, const android_dlextinfo *info) {
    if (g_forcegl.load() && is_vulkan_lib(path)) { forcegl_note(path); return nullptr; }
    return (o_adle_u && o_adle_u != h_adle_u) ? o_adle_u(path, flags, info) : android_dlopen_ext(path, flags, info);
}

/* New module version -> start a fresh log, so the top of codm_tex.log is always the installed version
   and nobody has to press "Clear log" after an update. Runs once per game launch, before the first L(). */
static void log_rotate_if_new_version() {
    FILE *f = fopen(LOGF, "r");
    if (!f) return;
    char line[512];
    bool old = false;
    const char *pre = "=== start ";
    size_t pl = strlen(pre), vl = strlen(VERSION);
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, pre, pl) != 0) continue;
        /* version token ends at the next space: "=== start v0.33 build=..." */
        if (strncmp(line + pl, VERSION, vl) != 0 || line[pl + vl] != ' ') { old = true; break; }
    }
    fclose(f);
    if (!old) return;
    std::lock_guard<std::mutex> g(mu);
    if (lf) { fclose(lf); lf = nullptr; }
    FILE *w = fopen(LOGF, "w");                    /* truncate */
    if (w) fclose(w);
    lf_bytes = 0;
}

/* ---------- Settings audit ----------
   A missing, zero-length or non-numeric settings file used to leave some values at an
   undefined "whatever the variable started as" (for example delay stayed 20 while the file
   said 0). Now every key has an explicit default; a broken file is reported (log + status)
   and rewritten atomically with that default. Missing files are only reported; load_cfg()
   creates them as before. */
struct CfgKey { const char *name; const char *path; int def; bool optional; };
static const CfgKey CFG_KEYS[] = {
    {"bias", "bias.txt", 0, false}, {"fps", "fps.txt", 0, false}, {"scale", "scale.txt", 0, false}, {"fz", "fz.txt", 1, false},
    {"th", "th.txt", 1, false}, {"core", "core.txt", 1, false}, {"near", "near.txt", 1, false}, {"blk", "blk.txt", 0, false},
    {"minsz", "minsz.txt", 64, false}, {"delay", "delay.txt", 0, false}, {"style", "style.txt", 0, false}, {"sedge", "sedge.txt", 1, false},
    {"flat", "flat.txt", 4, false}, {"testtex", "testtex.txt", 0, false}, {"ttsize", "ttsize.txt", 0, false}, {"ttsm", "ttsm.txt", 0, false},
    {"hookdelay", "hookdelay.txt", 0, true}, {"forcegl", "forcegl.txt", 1, false},
    {"nogrss", "nogrss.txt", 1, false},
    {"lowq", "lowq.txt", 0, false},
    {"nosmk", "nosmk.txt", 1, false},
};
static int g_scale_safety = 0;   /* >0 = render scale was switched off at this launch; value = the percent that was active */
static std::string g_cfg_note;   /* "" = no broken settings file; else e.g. "delay=empty,scale=invalid" */
static int g_cfg_missing = 0;    /* settings files that did not exist yet (reported, not an error) */

static void write_int_atomic(const char *path, int v) {
    std::string tmp = std::string(path) + ".tmp";
    FILE *f = fopen(tmp.c_str(), "w");
    if (!f) { unlink(tmp.c_str()); f = fopen(tmp.c_str(), "w"); }   /* root-owned leftover .tmp */
    if (!f) return;
    fprintf(f, "%d\n", v);
    fclose(f);
    chmod(tmp.c_str(), 0666);
    rename(tmp.c_str(), path);        /* also replaces a root-owned file: the folder belongs to the game */
}

static void cfg_audit() {
    g_cfg_note.clear(); g_cfg_missing = 0;
    for (const CfgKey &k : CFG_KEYS) {
        const char *kp = P(k.path);
        FILE *f = fopen(kp, "r");
        if (!f) {
            if (!k.optional && access(kp, F_OK) != 0) g_cfg_missing++;   /* normal on a fresh install; load_cfg() creates it */
            continue;
        }
        char buf[32]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f);
        buf[n] = 0;
        const char *why = nullptr;
        char *e = nullptr; (void)strtol(buf, &e, 10);
        bool blank = true; for (size_t i = 0; i < n; i++) if (buf[i] != ' ' && buf[i] != '\n' && buf[i] != '\r' && buf[i] != '\t') { blank = false; break; }
        if (blank) why = "empty"; else if (e == buf) why = "invalid";
        if (why) {
            if (!g_cfg_note.empty()) g_cfg_note += ",";
            g_cfg_note += std::string(k.name) + "=" + why;
            write_int_atomic(kp, k.def);
        }
    }
}

/* v1.0: this module has no WebUI and exactly one look: Flat Extreme + No Grass.
   The values below are the configuration verified live on Farm in v0.55c (cfg55),
   plus Flat Extreme. Every file that can change the look, disable the scope/menu
   fixes, or re-enable an experimental draw skip is rewritten on each launch, so
   leftover files from the old module cannot change what this module does. */
static void wint_file(const char *path, int v) {
    FILE *f = fopen(path, "w");
    if (f) { fprintf(f, "%d\n", v); fclose(f); }
}
static void write_fixed_look() {
    /* the look */
    wint_file(FLATF, 4); wint_file(TTEXF, 0); wint_file(STYF, 0); wint_file(BLKF, 0);
    wint_file(SEDF, 1); wint_file(TTSZF, 0); wint_file(TTSMF, 0);
    /* No Grass, exactly as verified in v0.55c (texture blanking at bind time,
       no draw skipping: gdraw/dz/gk/gksig/pskip all off) */
    wint_file(GRASSF, 1); wint_file(GRCOLF, 0); wint_file(DGREENF, 1); wint_file(DTERRALLF, 0);
    wint_file(PSKIPF, 0); wint_file(GTEXF, 0); wint_file(GKF, 0); wint_file(GKSIGF, 0);
    wint_file(GDRAWF, 0); wint_file(GD2KF, 0); wint_file(DZF, 0); wint_file(CENSUSF, 0);
    wint_file(SMOKEF, 1);
    /* nothing else altered: no render scale, no LOD bias, no FPS cap, no delay */
    wint_file(CFGF, 0); wint_file(FPSF, 0); wint_file(SCLF, 0); wint_file(MINF, 64);
    wint_file(DLYF, 0); wint_file(NEARF, 1); wint_file(LOWQF, 0); wint_file(FGLF, 1);
    wint_file(HDLYF, 0);
    /* Fix scope / Fix menu stay on: no custom skips, no disabled built-ins, no kill rules */
    FILE *f = fopen(SKIPF, "w"); if (f) fclose(f);
    f = fopen(BLOFFF, "w"); if (f) fclose(f);
    f = fopen(KILLF, "w"); if (f) fclose(f);
    /* program-name rule from the verified build */
    f = fopen(GKWF, "w"); if (f) { fprintf(f, "grass\n"); fclose(f); }
    f = fopen(GKW2F, "w"); if (f) { fprintf(f, "_DetailTex,_ColorAtten,_Scroll\n"); fclose(f); }
}

static void load_cfg() {
    write_fixed_look();
    log_rotate_if_new_version();
    g_scale_safety = 0;
    g_delay = 0;                                    /* explicit defaults for values whose file is missing or unreadable */
    g_scale = 0;
    cfg_audit();
    FILE *f = fopen(CFGF, "r");
    if (f) {
        int v = 2;
        if (fscanf(f, "%d", &v) == 1) g_bias = std::max(0, std::min(v, 6));
        fclose(f);
    } else {
        f = fopen(CFGF, "w");
        if (f) { fprintf(f, "0\n"); fclose(f); }
    }
    f = fopen(FPSF, "r");
    if (f) {
        int v = 0;
        if (fscanf(f, "%d", &v) == 1) g_fps = (v >= 20 && v <= 120) ? v : 0;
        fclose(f);
    } else {
        f = fopen(FPSF, "w");
        if (f) { fprintf(f, "0\n"); fclose(f); }
    }
    f = fopen(SCLF, "r");
    if (f) {
        int v = 65;
        if (fscanf(f, "%d", &v) == 1) g_scale = (v >= 20 && v <= 99) ? v : 0;
        fclose(f);
    } else {
        f = fopen(SCLF, "w");
        if (f) { fprintf(f, "0\n"); fclose(f); }
    }
    f = fopen(FZF, "r");
    if (f) {
        int v = 1;
        if (fscanf(f, "%d", &v) == 1) g_fz = v ? 1 : 0;
        fclose(f);
    } else {
        f = fopen(FZF, "w");
        if (f) { fprintf(f, "1\n"); fclose(f); }
    }
    f = fopen(THF, "r");
    if (f) {
        int v = 1;
        if (fscanf(f, "%d", &v) == 1) g_th = v ? 1 : 0;
        fclose(f);
    } else {
        f = fopen(THF, "w");
        if (f) { fprintf(f, "1\n"); fclose(f); }
    }
    f = fopen(NEARF, "r");
    if (f) {
        int v = 1;
        if (fscanf(f, "%d", &v) == 1) g_near = v ? 1 : 0;
        fclose(f);
    } else {
        f = fopen(NEARF, "w");
        if (f) { fprintf(f, "1\n"); fclose(f); }
    }
    /* v1.0: this module is Flat + No Grass only. Pixel blocks (blk) is never used, so it
       is forced off and the file rewritten — an old config cannot enable it. */
    g_blk = 0;
    f = fopen(BLKF, "w");
    if (f) { fprintf(f, "0\n"); fclose(f); }
    f = fopen(MINF, "r");
    if (f) {
        int v = 64;
        if (fscanf(f, "%d", &v) == 1) g_minsz = std::max(64, std::min(v, 2048));
        fclose(f);
    } else {
        f = fopen(MINF, "w");
        if (f) { fprintf(f, "64\n"); fclose(f); }
    }
    f = fopen(DLYF, "r");
    if (f) {
        int v = 0;
        if (fscanf(f, "%d", &v) == 1) g_delay = std::max(0, std::min(v, 120));
        fclose(f);
    } else {
        f = fopen(DLYF, "w");
        if (f) { fprintf(f, "0\n"); fclose(f); }
    }
    g_skip.clear();
    f = fopen(SKIPF, "r");
    if (f) {
        char ln[96];
        while (g_skip.size() < 128 && fgets(ln, sizeof ln, f)) {
            int a = 0, b = 0, c = 0;
            /* v0.38: %i also reads 0x9279 (hex); before, a hex format was read as 0 and the whole line was silently ignored */
            int n = sscanf(ln, "%i %i %i", &a, &b, &c);
            if (n == 2) g_skip.push_back({a, b, 0});
            else if (n == 3) g_skip.push_back({a, b, c});
            else if (ln[0] != '\n' && ln[0] != '#') L("SKIPRULE ignored (cannot read it): %.40s", ln);
        }
        for (auto &r : g_skip) L("SKIPRULE loaded fmt=%d a=%d b=%d (%s)\n", r.fmt, r.a, r.b, r.b ? "exact WxH" : (r.a ? "longest side" : "any size"));
        fclose(f);
    }
    g_bloff.clear();
    f = fopen(BLOFFF, "r");
    if (f) {
        char ln[96];
        while (g_bloff.size() < 16 && fgets(ln, sizeof ln, f)) {
            int a = 0, b = 0, c = 0;
            if (sscanf(ln, "%d %d %d", &a, &b, &c) == 3) g_bloff.push_back({a, b, c});
        }
        fclose(f);
    }
    /* v1.0: Detail Cut (style) is not part of this module's fixed look — forced off. */
    g_style = 0;
    f = fopen(STYF, "w");
    if (f) { fprintf(f, "0\n"); fclose(f); }
    f = fopen(SEDF, "r");
    if (f) {
        int v = 1;
        if (fscanf(f, "%d", &v) == 1) g_sedge = v ? 1 : 0;
        fclose(f);
    } else {
        f = fopen(SEDF, "w");
        if (f) { fprintf(f, "1\n"); fclose(f); }
    }
    /* v1.0: Flat Extreme is the whole point of this module. Strength 4 is forced and the
       file rewritten on every launch, so no old config can weaken or disable it. */
    g_flat = 4;
    f = fopen(FLATF, "w");
    if (f) { fprintf(f, "4\n"); fclose(f); }
    /* v1.2: big-atlas Flat tuning. Defaults live in the code (1024 / 0 / 8); the files are
       NOT rewritten, so a leftover or hand-written value keeps working for live tests. */
    f = fopen(FLATMINF, "r");
    if (f) { int v = 1024; if (fscanf(f, "%d", &v) == 1) g_flatmin = std::max(0, std::min(v, 8192)); fclose(f); }
    f = fopen(FLATMAXF, "r");
    if (f) { int v = 0; if (fscanf(f, "%d", &v) == 1) g_flatmax = std::max(0, std::min(v, 8192)); fclose(f); }
    f = fopen(FLATTGTF, "r");
    if (f) { int v = 8; if (fscanf(f, "%d", &v) == 1) g_flattgt = std::max(0, std::min(v, 256)); fclose(f); }
    f = fopen(FLATGATEF, "r");
    if (f) { int v = 0; if (fscanf(f, "%d", &v) == 1) g_flatgate = v ? 1 : 0; fclose(f); }
    /* v1.0: True Pixelated (testtex) is a different look — forced off. */
    g_testtex = 0;
    f = fopen(TTEXF, "w");
    if (f) { fprintf(f, "0\n"); fclose(f); }
    f = fopen(TTSZF, "r");
    if (f) {
        int v = 0;
        if (fscanf(f, "%d", &v) == 1) g_ttsize = std::max(-2, std::min(v, 3));
        fclose(f);
    } else {
        f = fopen(TTSZF, "w");
        if (f) { fprintf(f, "0\n"); fclose(f); }
    }
    f = fopen(TTSMF, "r");
    if (f) {
        int v = 0;
        if (fscanf(f, "%d", &v) == 1) g_ttsm = std::max(0, std::min(v, 1));
        fclose(f);
    } else {
        f = fopen(TTSMF, "w");
        if (f) { fprintf(f, "0\n"); fclose(f); }
    }
    if (FILE *ff = fopen(FULLF, "r")) {
        int fw = 0, fh = 0;
        if (fscanf(ff, "%d %d", &fw, &fh) == 2 && fw >= 640 && fw <= 8192 && fh >= 360 && fw >= fh) { g_fullw = fw; g_fullh = fh; }
        fclose(ff);
    }
    if (access(SCRASHF, F_OK) == 0) {           /* previous launch did not reach 120 frames with render scale active (crash OR closed early) */
        int prev = 0, fr = 0;
        FILE *mf = fopen(SCRASHF, "r");
        if (mf) { if (fscanf(mf, "%d %d", &prev, &fr) < 1) prev = 0; fclose(mf); }
        unlink(SCRASHF);
        /* v0.38: a launch that rendered 20+ frames was not a boot loop (the game was just closed): keep the user's scale. */
        if (fr >= 20) L("SAFETY: last launch rendered %d frames with render scale %d%% then ended: not treated as a crash, scale kept\n", fr, prev);
        else if (g_scale.load() > 0) {
            g_scale = 0;
            write_int_atomic(SCLF, 0);                 /* only scale.txt changes; no other setting is touched */
            L("SAFETY: last launch did not reach 120 frames with render scale %d%% on (crash or closed early) -> render scale forced OFF (scale.txt=0). Other settings unchanged.\n", prev);
            g_scale_safety = prev > 0 ? prev : 1;
        }
    }
    g_tstart = now_ns();
    /* v1.0: every effect needs OpenGL ES, so Force GL is always on. */
    g_forcegl = 1;
    f = fopen(FGLF, "w");
    if (f) { fprintf(f, "1\n"); fclose(f); }
    /* v1.0: this module is Flat Extreme + No Grass only. The look is forced on every
       launch and the files are rewritten, so an old config file cannot turn it off. */
    g_nogrss = 1;
    f = fopen(GRASSF, "w");
    if (f) { fprintf(f, "1\n"); fclose(f); }
    f = fopen(GRCOLF, "r");
    if (f) { int v = 0; if (fscanf(f, "%d", &v) == 1) g_grcol = v ? 1 : 0; fclose(f); }
    else { g_grcol = 0; f = fopen(GRCOLF, "w"); if (f) { fprintf(f, "0\n"); fclose(f); } }
    f = fopen(DGREENF, "r");
    if (f) { int v = 1; if (fscanf(f, "%d", &v) == 1) g_dgreen = v ? 1 : 0; fclose(f); }
    else { g_dgreen = 1; f = fopen(DGREENF, "w"); if (f) { fprintf(f, "1\n"); fclose(f); } }
    f = fopen(GDRAWF, "r");
    if (f) { int v = 1; if (fscanf(f, "%d", &v) == 1) g_gdraw = (v >= 0 && v <= 2) ? v : 1; fclose(f); }
    else { g_gdraw = 1; f = fopen(GDRAWF, "w"); if (f) { fprintf(f, "1\n"); fclose(f); } }
    f = fopen(GDMINF, "r");
    if (f) { int v = 16; if (fscanf(f, "%d", &v) == 1) g_gdmin = std::max(1, std::min(v, 4096)); fclose(f); }
    else { g_gdmin = 16; f = fopen(GDMINF, "w"); if (f) { fprintf(f, "16\n"); fclose(f); } }
    f = fopen(GDCNTF, "r");
    if (f) { int v = 800; if (fscanf(f, "%d", &v) == 1) g_gdcnt = std::max(8, std::min(v, 65536)); fclose(f); }
    else { g_gdcnt = 800; f = fopen(GDCNTF, "w"); if (f) { fprintf(f, "800\n"); fclose(f); } }
    f = fopen(GDSZF, "r");
    if (f) { int v = 256; if (fscanf(f, "%d", &v) == 1) g_gdsz = std::max(16, std::min(v, 4096)); fclose(f); }
    else { g_gdsz = 256; f = fopen(GDSZF, "w"); if (f) { fprintf(f, "256\n"); fclose(f); } }
    f = fopen(GD2KF, "r");
    if (f) { int v = 0; if (fscanf(f, "%d", &v) == 1) g_gd2k = (v >= 0 && v <= 2) ? v : 0; fclose(f); }
    else { g_gd2k = 0; f = fopen(GD2KF, "w"); if (f) { fprintf(f, "0\n"); fclose(f); } }
    f = fopen(DZF, "r");
    if (f) { int v = 1; if (fscanf(f, "%d", &v) == 1) g_dz = v ? 1 : 0; fclose(f); }
    else { g_dz = 1; f = fopen(DZF, "w"); if (f) { fprintf(f, "1\n"); fclose(f); } }
    f = fopen(DZMAXF, "r");
    if (f) { int v = 256; if (fscanf(f, "%d", &v) == 1) g_dzmax = std::max(16, std::min(v, 512)); fclose(f); }
    else { g_dzmax = 256; f = fopen(DZMAXF, "w"); if (f) { fprintf(f, "256\n"); fclose(f); } }
    f = fopen(CENSUSF, "r");
    if (f) { int v = 1; if (fscanf(f, "%d", &v) == 1) g_census = v ? 1 : 0; fclose(f); }
    else { g_census = 0; f = fopen(CENSUSF, "w"); if (f) { fprintf(f, "0\n"); fclose(f); } }
    f = fopen(GKF, "r");
    if (f) { int v = 40; if (fscanf(f, "%d", &v) == 1) g_gk = (v > 0 && v < 100000) ? v : 0; fclose(f); }
    else { g_gk = 40; f = fopen(GKF, "w"); if (f) { fprintf(f, "40\n"); fclose(f); } }
    f = fopen(GTEXF, "r");
    if (f) { int v = 0; if (fscanf(f, "%d", &v) == 1) g_gtexthr = std::max(0, std::min(v, 4096)); fclose(f); }
    else { g_gtexthr = 0; f = fopen(GTEXF, "w"); if (f) { fprintf(f, "0\n"); fclose(f); } }
    f = fopen(LOWQF, "r");
    if (f) { int v = 0; if (fscanf(f, "%d", &v) == 1) g_lowq = v ? 1 : 0; fclose(f); }
    else { g_lowq = 0; f = fopen(LOWQF, "w"); if (f) { fprintf(f, "0\n"); fclose(f); } }
    f = fopen(SMOKEF, "r");
    if (f) {
        int v = 0;
        if (fscanf(f, "%d", &v) == 1) g_nosmk = v ? 1 : 0;
        fclose(f);
    } else {
        g_nosmk = 0;
        f = fopen(SMOKEF, "w");
        if (f) { fprintf(f, "0\n"); fclose(f); }
    }
    f = fopen(COREF, "r");
    if (f) {
        int v = 1;
        if (fscanf(f, "%d", &v) == 1) g_core = v ? 1 : 0;
        fclose(f);
    } else {
        f = fopen(COREF, "w");
        if (f) { fprintf(f, "1\n"); fclose(f); }
    }
}

/* mode.txt:
     0 = idle
     1 = background thread only
     2 = thread + locate libunity (no hooks)
     3 = full hooks, installed by polling
     4 = hook libunity as soon as it loads (no polling thread) */
static int read_mode() {
    /* v26: the module always runs in mode 4. mode.txt is no longer a switch; it is only kept
       (and repaired here) so the status file shows the right value. A missing, empty or wrong file
       can no longer turn the module off. */
    int v = -1;
    FILE *f = fopen(MODEF, "r");
    if (f) {
        if (fscanf(f, "%d", &v) != 1) v = -1;
        fclose(f);
    }
    if (v != 4) {
        f = fopen(MODEF, "w");
        if (f) { fprintf(f, "4\n"); fclose(f); }
    }
    return 4;
}

/* hookdelay.txt: 0 = hook the moment libunity loads (default).
   N > 0 = wait N seconds after libunity appears, then hook. Slower, but can avoid
   clashes with other loaders / injectors that touch the same library at startup. */
static int read_hookdelay() {
    int v = 0;
    FILE *f = fopen(HDLYF, "r");
    if (f) {
        if (fscanf(f, "%d", &v) != 1) v = 0;
        fclose(f);
    }
    return std::max(0, std::min(v, 30));
}

/* Register every hook on a single libunity mapping */
static void reg_hooks(dev_t dv, ino_t in) {
    if (g_forcegl.load()) {
        lsplt::RegisterHook(dv, in, "dlopen", (void *)h_dlopen_u, (void **)&o_dlopen_u);
        lsplt::RegisterHook(dv, in, "android_dlopen_ext", (void *)h_adle_u, (void **)&o_adle_u);
    }
    lsplt::RegisterHook(dv, in, "dlsym", (void *)h_dlsym, (void **)&o_dlsym);
    lsplt::RegisterHook(dv, in, "eglGetProcAddress", (void *)h_egl, (void **)&o_egl);
    /* Box Loot spoof: PowerVR identity and the 2 GB RAM limit. No PVRTC
       advertisement, so the game keeps its normal ETC2/ASTC texture path.
       Registered together with the texture hooks so it is in place before
       Unity's first GPU query. */
    lsplt::RegisterHook(dv, in, "glGetString", (void *)h_glGetString, (void **)&o_glGetString);
    lsplt::RegisterHook(dv, in, "glGetIntegerv", (void *)h_glGetIntegerv, (void **)&o_glGetIntegerv);
    lsplt::RegisterHook(dv, in, "fopen", (void *)h_fopen, (void **)&real_fopen);
    lsplt::RegisterHook(dv, in, "__system_property_get", (void *)h_prop_get, (void **)&o_prop_get);
    lsplt::RegisterHook(dv, in, "__system_property_find", (void *)h_prop_find, (void **)&o_prop_find);
    lsplt::RegisterHook(dv, in, "sysconf", (void *)h_sysconf, (void **)&o_sysconf);
    lsplt::RegisterHook(dv, in, "glTexStorage2D", (void *)h_st, (void **)&o_st);
    if (g_style.load() || g_flat.load() || g_testtex.load()) lsplt::RegisterHook(dv, in, "glTexParameterf", (void *)h_tpf, (void **)&o_tpf);
    /* nogrss and nosmk call real_tp directly and need tl_bound tracked — include them in the guard */
    if (g_near.load() || g_style.load() || g_flat.load() || g_testtex.load() || g_nogrss.load() || g_nosmk.load()) {
        lsplt::RegisterHook(dv, in, "glTexParameteri", (void *)h_tp, (void **)&real_tp);
        lsplt::RegisterHook(dv, in, "glActiveTexture", (void *)h_act, (void **)&o_act);
        lsplt::RegisterHook(dv, in, "glBindTexture", (void *)h_bind, (void **)&o_bind);
        lsplt::RegisterHook(dv, in, "glDeleteTextures", (void *)h_del, (void **)&o_del);
        lsplt::RegisterHook(dv, in, "glSamplerParameteri", (void *)h_smp, (void **)&o_smp);
    }
    lsplt::RegisterHook(dv, in, "eglSwapBuffers", (void *)h_swap, (void **)&o_swap);
    lsplt::RegisterHook(dv, in, "eglCreateWindowSurface", (void *)h_cws, (void **)&o_cws);
    lsplt::RegisterHook(dv, in, "ANativeWindow_setBuffersGeometry", (void *)h_sbg, (void **)&o_sbg);
    /* Direct compressed uploads are the PVRTC/GLES2 path. No Grass needs this hook even
       when the freeze logger (and its timers) is off. */
    if (g_fz.load() || g_nogrss.load())
        lsplt::RegisterHook(dv, in, "glCompressedTexImage2D", (void *)h_cti2, (void **)&o_cti2);
    /* v0.45: No Grass draw probe. Instanced draws are the mesh grass path. */
    if (g_nogrss.load()) {
        lsplt::RegisterHook(dv, in, "glDrawElements", (void *)h_de, (void **)&o_de);
        lsplt::RegisterHook(dv, in, "glDrawArrays", (void *)h_da, (void **)&o_da);
        lsplt::RegisterHook(dv, in, "glDrawElementsInstanced", (void *)h_dei, (void **)&o_dei);
        lsplt::RegisterHook(dv, in, "glDrawArraysInstanced", (void *)h_dai, (void **)&o_dai);
        /* v0.55: remaining GLES draw entry points. lsplt may fail to find some of these in
           libunity's relocation table; wrap() still intercepts them when Unity resolves
           them through dlsym/eglGetProcAddress. */
        lsplt::RegisterHook(dv, in, "glDrawRangeElements", (void *)h_dre, (void **)&o_dre);
        lsplt::RegisterHook(dv, in, "glDrawRangeElementsBaseVertex", (void *)h_drev, (void **)&o_drev);
        lsplt::RegisterHook(dv, in, "glDrawElementsBaseVertex", (void *)h_debv, (void **)&o_debv);
        lsplt::RegisterHook(dv, in, "glDrawArraysIndirect", (void *)h_dai2, (void **)&o_dai2);
        lsplt::RegisterHook(dv, in, "glDrawElementsIndirect", (void *)h_dei2, (void **)&o_dei2);
        lsplt::RegisterHook(dv, in, "glMultiDrawArrays", (void *)h_mda, (void **)&o_mda);
        lsplt::RegisterHook(dv, in, "glMultiDrawElements", (void *)h_mde, (void **)&o_mde);
        lsplt::RegisterHook(dv, in, "glMultiDrawElementsBaseVertex", (void *)h_mdev, (void **)&o_mdev);
        /* v0.45c: single-mip foliage is filled through the sub-image path. */
        lsplt::RegisterHook(dv, in, "glCompressedTexSubImage2D", (void *)h_ctsi2, (void **)&o_ctsi2);
        /* v0.46: program census + kill list need to know the bound shader. */
        lsplt::RegisterHook(dv, in, "glUseProgram", (void *)h_up, (void **)&o_up);
        /* v0.47: program introspection for the name-based grass rule. */
        lsplt::RegisterHook(dv, in, "glLinkProgram", (void *)h_link, (void **)&o_link);
        lsplt::RegisterHook(dv, in, "glProgramBinary", (void *)h_pbin, (void **)&o_pbin);
        lsplt::RegisterHook(dv, in, "glDeleteProgram", (void *)h_dp, (void **)&o_dp);
    }
    if (g_fz.load()) {
        lsplt::RegisterHook(dv, in, "glCompileShader", (void *)h_comp, (void **)&o_comp);
        if (!g_nogrss.load()) {
            lsplt::RegisterHook(dv, in, "glLinkProgram", (void *)h_link, (void **)&o_link);
            lsplt::RegisterHook(dv, in, "glProgramBinary", (void *)h_pbin, (void **)&o_pbin);
        }
        lsplt::RegisterHook(dv, in, "glBufferData", (void *)h_buf, (void **)&o_buf);
        lsplt::RegisterHook(dv, in, "glTexImage2D", (void *)h_ti2, (void **)&o_ti2);
        lsplt::RegisterHook(dv, in, "glTexSubImage2D", (void *)h_tsi2, (void **)&o_tsi2);
        lsplt::RegisterHook(dv, in, "glCompressedTexSubImage2D", (void *)h_ctsi2, (void **)&o_ctsi2);
        lsplt::RegisterHook(dv, in, "glTexStorage3D", (void *)h_ts3, (void **)&o_ts3);
    }
}

/* ---------- Mode 4: hook libunity right after it is loaded ---------- */
static std::atomic<bool> g_hooked{false};
static void *(*o_adle)(const char *, int, const android_dlextinfo *) = nullptr;
static void *h_adle(const char *path, int flags, const android_dlextinfo *info);

/* ---------- Coexistence diagnostics (v0.37, log only, no behaviour change) ----------
   chain_report: after CommitHook, say which library owns the function our hook will call as "original".
   A system library (libEGL, libandroid, libdl...) = clean. An app/anonymous mapping = another injector hooked that slot first.
   maps_report: executable mappings that are neither system libraries nor the game's own libs. */
static bool is_system_path(const std::string &p) {
    static const char *pre[] = {"/system/", "/system_ext/", "/apex/", "/vendor/", "/product/", "/odm/", "/linkerconfig/"};
    for (const char *x : pre) if (p.compare(0, strlen(x), x) == 0) return true;
    return false;
}
struct MapOwner { bool found = false; char perms[8] = {0}; std::string path; };
static MapOwner owner_of(const void *ptr) {
    MapOwner o;
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return o;
    char line[768];
    unsigned long long a = (unsigned long long)(uintptr_t)ptr;
    while (fgets(line, sizeof line, f)) {
        unsigned long long s0 = 0, e0 = 0; char pm[8] = {0}; int off = 0;
        if (sscanf(line, "%llx-%llx %7s %*s %*s %*s %n", &s0, &e0, pm, &off) < 3) continue;
        if (a < s0 || a >= e0) continue;
        o.found = true; memcpy(o.perms, pm, sizeof pm);
        o.path = off > 0 ? line + off : "";
        while (!o.path.empty() && (o.path.back() == '\n' || o.path.back() == ' ')) o.path.pop_back();
        break;
    }
    fclose(f);
    return o;
}
static void chain_report(const char *tag) {
    struct C { const char *name; void *ptr; };
    C c[] = {
        {"android_dlopen_ext", (void *)o_adle}, {"dlsym", (void *)o_dlsym}, {"eglGetProcAddress", (void *)o_egl},
        {"glTexStorage2D", (void *)o_st}, {"eglSwapBuffers", (void *)o_swap},
        {"eglCreateWindowSurface", (void *)o_cws}, {"ANativeWindow_setBuffersGeometry", (void *)o_sbg},
    };
    std::string foreign;
    for (auto &x : c) {
        if (!x.ptr) { L("CHAIN %s %s orig=null (not imported by the hooked library)\n", tag, x.name); continue; }
        MapOwner o = owner_of(x.ptr);
        bool fr = !o.found || o.path.empty() || !is_system_path(o.path);
        L("CHAIN %s %s orig=%p in=%s perms=%s foreign=%d\n", tag, x.name, x.ptr,
          o.found ? (o.path.empty() ? "[anon]" : o.path.c_str()) : "[unmapped]", o.perms, fr ? 1 : 0);
        if (fr) { if (!foreign.empty()) foreign += ","; foreign += x.name; }
    }
    st_set("chain_foreign", foreign.empty() ? "none" : foreign);
}
static void maps_report(const char *tag) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[768];
    std::set<std::string> seen;
    int anon_x = 0, shown = 0, total = 0;
    while (fgets(line, sizeof line, f)) {
        char pm[8] = {0}; int off = 0;
        if (sscanf(line, "%*[0-9a-fA-F]-%*[0-9a-fA-F] %7s %*s %*s %*s %n", pm, &off) < 1) continue;
        if (pm[2] != 'x') continue;                           /* executable mappings only */
        std::string p = off > 0 ? line + off : "";
        while (!p.empty() && (p.back() == '\n' || p.back() == ' ')) p.pop_back();
        if (p.empty()) { anon_x++; continue; }
        if (p[0] != '/' || is_system_path(p) || p.find(PKG) != std::string::npos) continue;
        if (!seen.insert(p).second) continue;
        total++;
        if (shown < 24) { shown++; L("MAPS %s non-system exec: %s\n", tag, p.c_str()); }
    }
    fclose(f);
    L("MAPS %s non_system_exec=%d anon_exec_no_path=%d\n", tag, total, anon_x);
    st_seti("maps_nonsys", total); st_seti("maps_anon_exec", anon_x);
}

static void install_unity_hooks() {
    if (g_hooked.exchange(true)) return;
    for (auto &m : lsplt::MapInfo::Scan()) {
        const std::string &p = m.path;
        if (p.size() < 12 || p.compare(p.size() - 12, 12, "/libunity.so") != 0) continue;
        st_set("stage", "hooking");              /* if the game dies inside CommitHook, codm_tex.status stops at "hooking" */
        maps_report("pre-commit");
        reg_hooks(m.dev, m.inode);
        L("pre-commit (unity)\n");
        bool ok = lsplt::CommitHook();
        g_hook_state = ok ? 1 : 2;
        st_set("hook", ok ? "committed" : "commit_failed"); st_set("stage", "hooked");
        L("commit=%d (unity)\n", (int)ok);
        chain_report("unity");
        return;
    }
    st_set("lib", "not_in_maps");
    L("libunity not found in maps\n");
    g_hooked = false;
}

static void *h_adle(const char *path, int flags, const android_dlextinfo *info) {
    { static std::atomic<int> first{0}; if (!first.exchange(1)) { st_set("adle_first", "1"); L("adle first call: %s\n", path ? path : "(null)"); } }
    auto oa = (o_adle && o_adle != h_adle) ? o_adle : nullptr;
    void *r = oa ? oa(path, flags, info) : android_dlopen_ext(path, flags, info);
    if (r && path) {
        size_t n = strlen(path);
        if (n >= 11 && !strcmp(path + n - 11, "libunity.so")) {
            st_set("lib", "loaded"); st_set("stage", "lib_loaded");
            L("dlopen libunity done: %s\n", path);
            install_unity_hooks();
        }
    }
    return r;
}

static void hook_nativeloader() {
    for (auto &m : lsplt::MapInfo::Scan()) {
        const std::string &p = m.path;
        if (p.size() < 19 || p.compare(p.size() - 19, 19, "/libnativeloader.so") != 0) continue;
        lsplt::RegisterHook(m.dev, m.inode, "android_dlopen_ext", (void *)h_adle, (void **)&o_adle);
        st_set("stage", "nl_hooking");
        bool ok = lsplt::CommitHook();
        L("nativeloader hook commit=%d\n", (int)ok);
        st_set("nl_hook", ok ? "committed" : "commit_failed"); st_set("stage", "nl_hooked");
        return;
    }
    L("libnativeloader not found\n");
    st_set("nl_hook", "not_found");
}

static void log_start(int mode) {
#if defined(__aarch64__)
    const char *abi = "arm64-v8a";
#elif defined(__arm__)
    const char *abi = "armeabi-v7a";
#else
    const char *abi = "other";
#endif
    L("=== start %s build=%s %s abi=%s mode=%d bias=%d fpscap=%d scale=%d fz=%d th=%d core=%d near=%d blk=%d min=%d delay=%d skip=%d style=%d sedge=%d flat=%d flatmin=%d flatmax=%d flattgt=%d flatgate=%d testtex=%d ttsize=%d ttsm=%d forcegl=%d boxloot=%d nogrss=%d grcol=%d dgreen=%d gtex=%d gkw=%s gkw2=%s lowq=%d nosmk=%d builtin=%d ===\n",
      VERSION, __DATE__, __TIME__, abi, mode, g_bias.load(), g_fps.load(), g_scale.load(), g_fz.load(), g_th.load(), g_core.load(), g_near.load(), g_blk.load(), g_minsz.load(), g_delay.load(), (int)g_skip.size(), g_style.load(), g_sedge.load(), g_flat.load(), g_flatmin.load(), g_flatmax.load(), g_flattgt.load(), g_flatgate.load(), g_testtex.load(), g_ttsize.load(), g_ttsm.load(), g_forcegl.load(), g_boxloot.load(), g_nogrss.load(), g_grcol.load(), g_dgreen.load(), g_gtexthr.load(), g_kw, g_kw2, g_lowq.load(), g_nosmk.load(), (int)(sizeof g_builtin / sizeof g_builtin[0]));
    st_set("ver", VERSION); st_seti("pid", (long long)getpid()); st_set("abi", abi); st_set("stage", "started");
    st_set("forcegl", g_forcegl.load() ? "on" : "off");
    st_set("boxloot", g_boxloot.load() ? "on" : "off");
    st_seti("started", (long long)time(nullptr));
    st_seti("live_fps", g_fps.load()); st_set("dir", g_dir); st_set("live", "1");
    st_set("scale_safety", g_scale_safety > 0 ? "forced_off_prev_" + std::to_string(g_scale_safety) : "no");
    st_set("cfg_bad", g_cfg_note.empty() ? "none" : g_cfg_note); st_seti("cfg_missing", g_cfg_missing);
    if (!g_cfg_note.empty()) L("CFG invalid or missing settings were replaced by defaults: %s\n", g_cfg_note.c_str());
    if (g_delay.load() > 0) L("NOTE delay=%d: textures created in the first %d s are modified once the delay is over (v0.38 revisits them)\n", g_delay.load(), g_delay.load());
}

/* ---------- Crash-in-hook breaker (v0.40) ----------
   The status file is rewritten at every stage. If the previous launch left "hooking" / "nl_hooking" behind, the game
   died inside CommitHook. Hooks are then skipped (hooksafe.txt=1) so the game starts clean.
   There is no WebUI in this module: delete hooksafe.txt from the game's files folder to retry. */
static int g_safe = 0;
static std::string g_safe_why = "no";
static std::string read_status_key(const char *key) {
    FILE *f = fopen(STATF, "r");
    if (!f) return "";
    char line[256]; std::string out; size_t kl = strlen(key);
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, key, kl) == 0 && line[kl] == '=') { out = line + kl + 1; while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back(); break; }
    }
    fclose(f);
    return out;
}
static void decide_safe(const std::string &prev_stage) {
    g_safe = 0; g_safe_why = "no";
    int v = 0;
    if (FILE *f = fopen(HSAFEF, "r")) { if (fscanf(f, "%d", &v) != 1) v = 0; fclose(f); }
    if (v == 1) { g_safe = 1; g_safe_why = "hooksafe_file"; }
    else if (prev_stage == "hooking" || prev_stage == "nl_hooking") {
        g_safe = 1; g_safe_why = "crash_in_" + prev_stage;
        write_int_atomic(HSAFEF, 1);
    }
    st_seti("hooksafe", g_safe); st_set("safe_why", g_safe_why);
    if (g_safe) { st_set("stage", "safe_mode"); __android_log_print(ANDROID_LOG_WARN, "codm_tex", "%s safe mode: hooks skipped (%s)", VERSION, g_safe_why.c_str()); }
}

static void run(int mode) {
    load_cfg();
    std::set<std::pair<dev_t, ino_t>> done;
    std::map<std::pair<dev_t, ino_t>, int64_t> first;   /* when libunity was first seen */
    log_start(mode);
    if (g_safe) { L("SAFE MODE: hooks skipped (%s). Delete %s and restart CODM to retry.\n", g_safe_why.c_str(), HSAFEF); st_set("stage", "safe_mode"); return; }
    int hd = read_hookdelay();
    int64_t settle_ns = (int64_t)std::max(3, hd) * 1000000000LL;   /* wait this long after libunity appears */
    if (mode >= 3) L("HOOK late: %d s after libunity appears\n", std::max(3, hd));
    int total = (mode == 1) ? 60 : 1200;
    for (int i = 0; i < total; i++) {
        if (mode >= 2) {
            bool added = false;
            for (auto &m : lsplt::MapInfo::Scan()) {
                const std::string &p = m.path;
                if (p.size() < 12 || p.compare(p.size() - 12, 12, "/libunity.so") != 0) continue;
                std::pair<dev_t, ino_t> key{m.dev, m.inode};
                if (done.count(key)) continue;
                auto it = first.find(key);
                if (it == first.end()) { first[key] = now_ns(); st_set("lib", "seen"); st_set("stage", "lib_loaded"); L("SEEN libunity i=%d\n", i); continue; }
                if (now_ns() - it->second < settle_ns) continue;   /* give libunity time to finish loading */
                done.insert(key);
                if (mode == 2) { L("mode2: stable, no hooks\n"); continue; }
                reg_hooks(m.dev, m.inode);
                added = true;
            }
            if (added) {
                L("pre-commit\n");
                st_set("stage", "hooking");
                maps_report("pre-commit-late");
                bool ok = lsplt::CommitHook();
                g_hook_state = ok ? 1 : 2;
                st_set("hook", ok ? "committed" : "commit_failed"); st_set("stage", "hooked");
                L("commit=%d\n", (int)ok);
                chain_report("late");
            }
        }
        sleep(1);
    }
}

class M : public zygisk::ModuleBase {
    zygisk::Api *api; JNIEnv *env; bool target = false;
public:
    void onLoad(zygisk::Api *a, JNIEnv *e) override { api = a; env = e; }
    void preAppSpecialize(zygisk::AppSpecializeArgs *args) override {
        const char *n = env->GetStringUTFChars(args->nice_name, nullptr);
        target = n && strcmp(n, PKG) == 0;
        g_app_dir[0] = 0;
        if (!target && args->app_data_dir) {          /* clones / secondary users may use another process name */
            const char *d = env->GetStringUTFChars(args->app_data_dir, nullptr);
            if (d && strstr(d, PKG)) target = true;
            if (d) env->ReleaseStringUTFChars(args->app_data_dir, d);
        }
        if (target && args->app_data_dir) {               /* v0.40: remember where this copy of the game keeps its data */
            const char *d = env->GetStringUTFChars(args->app_data_dir, nullptr);
            if (d && strlen(d) < sizeof g_app_dir) snprintf(g_app_dir, sizeof g_app_dir, "%s", d);
            if (d) env->ReleaseStringUTFChars(args->app_data_dir, d);
        }
        /* Breadcrumb in logcat (tag codm_tex) for the game and anything that looks like it, so a
           "module never loaded" report can be told apart from "process name did not match". */
        if (n && (target || strstr(n, "garena") || strstr(n, "codm")))
            __android_log_print(ANDROID_LOG_INFO, "codm_tex", "%s preAppSpecialize nice_name=%s uid=%d target=%d", VERSION, n, (int)args->uid, (int)target);
        if (n) env->ReleaseStringUTFChars(args->nice_name, n);
        if (!target) api->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }
    void postAppSpecialize(const zygisk::AppSpecializeArgs *) override {
        if (!target) return;
        /* First thing the game process does: leave proof in logcat and in the status file, before any
           other settings / log work, so "module never loaded" can be told apart from "loaded, no log". */
        set_dir(g_app_dir[0] ? g_app_dir : nullptr);
        std::string prev_stage = read_status_key("stage");      /* BEFORE the first st_set below overwrites the file */
        int dir_ok = access(g_dir, W_OK) == 0;
        __android_log_print(ANDROID_LOG_INFO, "codm_tex", "%s postAppSpecialize target pid=%d dir_writable=%d", VERSION, (int)getpid(), dir_ok);
        st_set("ver", VERSION); st_seti("pid", (long long)getpid()); st_set("stage", "injected");
        st_seti("injected", (long long)time(nullptr)); st_set("dir_writable", dir_ok ? "yes" : "no"); st_set("dir", g_dir);
        st_set("live", "1");
        decide_safe(prev_stage);
        int mode = read_mode();
        if (mode == 4) {
            if (g_safe) { load_cfg(); log_start(4); L("SAFE MODE: hooks skipped (%s). Delete %s and restart CODM to retry.\n", g_safe_why.c_str(), HSAFEF); st_set("stage", "safe_mode"); return; }
            if (read_hookdelay() > 0) { std::thread(run, 3).detach(); return; }   /* late hooking: run() logs its own start line */
            load_cfg();
            log_start(4);
            L("HOOK early (at libunity load)\n");
            hook_nativeloader();
            return;
        }
        if (mode >= 1) std::thread(run, mode).detach();
    }
};
REGISTER_ZYGISK_MODULE(M)
