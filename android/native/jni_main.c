/* JNI host for the lifted game: runs tm_run on a big-stack thread, mirrors
 * the runtime log into logcat and a ring the UI polls, reports fatal signals
 * with the guest state of the faulting thread, hands the activity's Surface to
 * the DXVK window-system glue and forwards gamepad/keyboard input. */
#define _GNU_SOURCE
#include "tmrt.h"
#ifdef AC_LAZY_JIT
#include "ac_jit.h"
#endif
#include <jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <pthread.h>
#include <dlfcn.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_status[512] = "";
#define TAIL_LINES 60
static char g_tail[TAIL_LINES][256];
static int g_tail_n;
static char g_paths[4][1024];
static FILE *g_logfile;

static void log_sink(int level, const char *line) {
    int prio = level == TM_LOG_ERR ? ANDROID_LOG_ERROR : level == TM_LOG_WARN ? ANDROID_LOG_WARN : ANDROID_LOG_INFO;
    __android_log_print(prio, "AC2Recomp", "[%u] %s", tm_thread_id(), line);
    pthread_mutex_lock(&g_mu);
    snprintf(g_tail[g_tail_n % TAIL_LINES], 256, "%s", line);
    g_tail_n++;
    if (g_logfile) { fprintf(g_logfile, "[%u] %s\n", tm_thread_id(), line); fflush(g_logfile); }
    pthread_mutex_unlock(&g_mu);
}
static void status_sink(const char *line) {
    pthread_mutex_lock(&g_mu);
    snprintf(g_status, sizeof g_status, "%s", line);
    pthread_mutex_unlock(&g_mu);
}

static void on_signal(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    uintptr_t a = (uintptr_t)si->si_addr, b = (uintptr_t)g_mem_base;
    char msg[256];
    uint32_t fn = tm_cpu_bound() ? g_cur_func : 0;      /* host-only threads have no guest state */
    if (a >= b && a < b + 0x100000000ull)
        snprintf(msg, sizeof msg, "signal %d at guest address %08X in guest function %08X", sig, (unsigned)(a - b), fn);
    else
        snprintf(msg, sizeof msg, "signal %d at host address %p in guest function %08X", sig, si->si_addr, fn);
    status_sink(msg);
    TM_ERR("CRASH: %s", msg);
    tm_dump_state(msg);
    sleep(30);   /* keep the process (and status) visible for the UI poll */
    _exit(128 + sig);
}

static void fatal_hold(const char *why) {
    (void)why;
    /* keep the activity alive with the stop reason on screen */
    for (;;) pause();
}

extern const char *acGetVulkanDriverSummary(void);
extern void dxvkAndroidSetRenderSize(uint32_t width, uint32_t height);
void tm_user32_set_screen(int w, int h);
void tm_user32_set_fill(int on);

static int g_surf_w, g_surf_h;
static int g_render_w, g_render_h;
static unsigned long g_ram_mb;
static int g_dxvk_vram_mb;

static void compute_render_size(int sw, int sh, int *ow, int *oh) {
    if (sw <= 0 || sh <= 0) { *ow = 0; *oh = 0; return; }
    const char *spec = getenv("AC_RESOLUTION");
    if (!spec || !*spec || strcmp(spec, "native") == 0) { *ow = sw; *oh = sh; return; }
    int w = 0, h = 0;
    if (sscanf(spec, "%dx%d", &w, &h) == 2 && w >= 320 && h >= 240) {
        if (w > sw) w = sw;
        if (h > sh) h = sh;
        *ow = w & ~1; *oh = h & ~1;
        return;
    }
    int target_h = atoi(spec);
    if (target_h >= 240 && sh > target_h) {
        int rh = target_h & ~1;
        int rw = ((int)(((int64_t)sw * rh) / sh) + 1) & ~1;
        if (rw < 320) rw = 320;
        if (rw > sw) rw = sw & ~1;
        *ow = rw; *oh = rh;
        return;
    }
    *ow = sw; *oh = sh;
}

static void mkdir_p_local(const char *path) {
    char buf[1200];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(buf, 0775); *p = '/'; }
    }
    mkdir(buf, 0775);
}

/* Keep Assassin2.ini DisplayWidth/DisplayHeight aligned with the Launcher's Resolution setting
 * and optionally apply a Launcher Graphics Quality preset (AC_GRAPHICS=high|medium|low).
 * Also creates Assassin2.ini on first launch so AC2 never falls back to stretched 1280x1024. */
static void sync_ini_settings(const char *user_dir, int rw, int rh) {
    if (!user_dir || rw <= 0 || rh <= 0) return;
    const char *gfx = getenv("AC_GRAPHICS");
    int preset = -1; /* -1 = in-game, 0 = low, 1 = medium, 2 = high */
    if (gfx && strcmp(gfx, "low") == 0) preset = 0;
    else if (gfx && strcmp(gfx, "medium") == 0) preset = 1;
    else if (gfx && strcmp(gfx, "high") == 0) preset = 2;

    int env_q = (preset == 2) ? 3 : (preset == 1) ? 1 : 0;
    int tex_q = (preset == 2) ? 2 : (preset == 1) ? 1 : 0;
    int shd_q = (preset == 2) ? 2 : (preset == 1) ? 1 : 0;
    int ref_q = (preset == 2) ? 2 : (preset == 1) ? 1 : 0;
    int chr_q = (preset == 2) ? 2 : (preset == 1) ? 1 : 0;
    int postfx = (preset == 0) ? 0 : 1;

    char dir[1150], path[1200], tmp[1220];
    snprintf(dir, sizeof dir, "%s/Users/Player/AppData/Roaming/Ubisoft/Assassin's Creed 2", user_dir);
    snprintf(path, sizeof path, "%s/Assassin2.ini", dir);
    FILE *in = fopen(path, "r");
    if (!in) {
        mkdir_p_local(dir);
        FILE *fp = fopen(path, "w");
        if (!fp) return;
        fprintf(fp, "[Graphics]\n");
        fprintf(fp, "MonitorDesc=Vulkan Display Adapter\n");
        fprintf(fp, "DisplayWidth=%d\n", rw);
        fprintf(fp, "DisplayHeight=%d\n", rh);
        fprintf(fp, "RefreshRate=60\n");
        fprintf(fp, "MultiSampleType=0\n");
        fprintf(fp, "VSync=1\n");
        if (preset >= 0) {
            fprintf(fp, "EnvironmentQuality=%d\n", env_q);
            fprintf(fp, "TextureQuality=%d\n", tex_q);
            fprintf(fp, "ShadowQuality=%d\n", shd_q);
            fprintf(fp, "ReflectionQuality=%d\n", ref_q);
            fprintf(fp, "CharacterQuality=%d\n", chr_q);
            fprintf(fp, "PostFX=%d\n", postfx);
        }
        fclose(fp);
        return;
    }
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *out = fopen(tmp, "w");
    if (!out) { fclose(in); return; }
    char line[512];
    int changed = 0, in_gfx = 0;
    int seen_w = 0, seen_h = 0, seen_env = 0, seen_tex = 0, seen_shd = 0, seen_ref = 0, seen_chr = 0, seen_pfx = 0, seen_ms = 0;
    while (fgets(line, sizeof line, in)) {
        if (line[0] == '[') {
            if (in_gfx) {
                if (!seen_w) { fprintf(out, "DisplayWidth=%d\n", rw); changed = 1; }
                if (!seen_h) { fprintf(out, "DisplayHeight=%d\n", rh); changed = 1; }
                if (preset >= 0) {
                    if (!seen_env) { fprintf(out, "EnvironmentQuality=%d\n", env_q); changed = 1; }
                    if (!seen_tex) { fprintf(out, "TextureQuality=%d\n", tex_q); changed = 1; }
                    if (!seen_shd) { fprintf(out, "ShadowQuality=%d\n", shd_q); changed = 1; }
                    if (!seen_ref) { fprintf(out, "ReflectionQuality=%d\n", ref_q); changed = 1; }
                    if (!seen_chr) { fprintf(out, "CharacterQuality=%d\n", chr_q); changed = 1; }
                    if (!seen_pfx) { fprintf(out, "PostFX=%d\n", postfx); changed = 1; }
                    if (!seen_ms)  { fprintf(out, "MultiSampleType=0\n"); changed = 1; }
                }
            }
            in_gfx = (strncmp(line, "[Graphics]", 10) == 0);
            fputs(line, out);
            continue;
        }
        if (in_gfx && strncmp(line, "DisplayWidth=", 13) == 0) {
            fprintf(out, "DisplayWidth=%d\n", rw); seen_w = 1; changed = 1;
        } else if (in_gfx && strncmp(line, "DisplayHeight=", 14) == 0) {
            fprintf(out, "DisplayHeight=%d\n", rh); seen_h = 1; changed = 1;
        } else if (in_gfx && preset >= 0 && strncmp(line, "EnvironmentQuality=", 19) == 0) {
            fprintf(out, "EnvironmentQuality=%d\n", env_q); seen_env = 1; changed = 1;
        } else if (in_gfx && preset >= 0 && strncmp(line, "TextureQuality=", 15) == 0) {
            fprintf(out, "TextureQuality=%d\n", tex_q); seen_tex = 1; changed = 1;
        } else if (in_gfx && preset >= 0 && strncmp(line, "ShadowQuality=", 14) == 0) {
            fprintf(out, "ShadowQuality=%d\n", shd_q); seen_shd = 1; changed = 1;
        } else if (in_gfx && preset >= 0 && strncmp(line, "ReflectionQuality=", 18) == 0) {
            fprintf(out, "ReflectionQuality=%d\n", ref_q); seen_ref = 1; changed = 1;
        } else if (in_gfx && preset >= 0 && strncmp(line, "CharacterQuality=", 17) == 0) {
            fprintf(out, "CharacterQuality=%d\n", chr_q); seen_chr = 1; changed = 1;
        } else if (in_gfx && preset >= 0 && strncmp(line, "PostFX=", 7) == 0) {
            fprintf(out, "PostFX=%d\n", postfx); seen_pfx = 1; changed = 1;
        } else if (in_gfx && preset >= 0 && strncmp(line, "MultiSampleType=", 16) == 0) {
            fprintf(out, "MultiSampleType=0\n"); seen_ms = 1; changed = 1;
        } else {
            fputs(line, out);
        }
    }
    if (in_gfx) {
        if (!seen_w) { fprintf(out, "DisplayWidth=%d\n", rw); changed = 1; }
        if (!seen_h) { fprintf(out, "DisplayHeight=%d\n", rh); changed = 1; }
        if (preset >= 0) {
            if (!seen_env) { fprintf(out, "EnvironmentQuality=%d\n", env_q); changed = 1; }
            if (!seen_tex) { fprintf(out, "TextureQuality=%d\n", tex_q); changed = 1; }
            if (!seen_shd) { fprintf(out, "ShadowQuality=%d\n", shd_q); changed = 1; }
            if (!seen_ref) { fprintf(out, "ReflectionQuality=%d\n", ref_q); changed = 1; }
            if (!seen_chr) { fprintf(out, "CharacterQuality=%d\n", chr_q); changed = 1; }
            if (!seen_pfx) { fprintf(out, "PostFX=%d\n", postfx); changed = 1; }
            if (!seen_ms)  { fprintf(out, "MultiSampleType=0\n"); changed = 1; }
        }
    }
    fclose(in);
    fclose(out);
    if (changed) rename(tmp, path);
    else unlink(tmp);
}

static void *boot(void *arg) {
    (void)arg;
    tm_path_set_roots(g_paths[1], g_paths[2], g_paths[3]);
    char lp[1100]; snprintf(lp, sizeof lp, "%s/ac2recomp.log", g_paths[2]);
    g_logfile = fopen(lp, "w");
    TM_INFO("%s", acGetVulkanDriverSummary());
    {
        const char *res = getenv("AC_RESOLUTION");
        const char *gfx = getenv("AC_GRAPHICS");
        TM_INFO("render resolution: %dx%d (surface %dx%d, AC_RESOLUTION=%s, AC_GRAPHICS=%s)",
                g_render_w, g_render_h, g_surf_w, g_surf_h,
                (res && *res) ? res : "native", (gfx && *gfx) ? gfx : "ingame");
        TM_INFO("device RAM: %lu MB (DXVK maxAvailableMemory=%d MB, lowRamMode=%s)",
                g_ram_mb, g_dxvk_vram_mb, (g_ram_mb > 0 && g_ram_mb <= 6656) ? "on" : "off");
        sync_ini_settings(g_paths[2], g_render_w, g_render_h);
    }
    int r = tm_run(g_paths[0]);
    tm_status("Guest entry returned %d", r);
    return NULL;
}

static void rumble_init(JNIEnv *env, jclass c);
extern void acLoadCustomVulkanDriver(JNIEnv *env, const char *tempDir);
JNIEXPORT void JNICALL Java_ch_plum_ac2recomp_MainActivity_nativeStart(JNIEnv *env, jclass c, jstring exe, jstring game, jstring user, jstring temp) {
    (void)c;
    jstring s[4] = { exe, game, user, temp };
    for (int i = 0; i < 4; i++) { const char *u = (*env)->GetStringUTFChars(env, s[i], NULL); snprintf(g_paths[i], 1024, "%s", u); (*env)->ReleaseStringUTFChars(env, s[i], u); }
    acLoadCustomVulkanDriver(env, g_paths[3]);
    if (g_surf_w > 0 && g_surf_h > 0) {
        compute_render_size(g_surf_w, g_surf_h, &g_render_w, &g_render_h);
        tm_user32_set_screen(g_render_w, g_render_h);
        dxvkAndroidSetRenderSize((uint32_t)g_render_w, (uint32_t)g_render_h);
    }
    /* DXVK writes its log and pipeline state cache next to the user data
     * (the process working directory is not writable on Android). */
    setenv("DXVK_LOG_PATH", g_paths[2], 1);
    setenv("DXVK_STATE_CACHE_PATH", g_paths[2], 1);
    {
        long pages = sysconf(_SC_PHYS_PAGES);
        long psize = sysconf(_SC_PAGESIZE);
        g_ram_mb = (pages > 0 && psize > 0) ? (unsigned long)(((uint64_t)pages * (uint64_t)psize) >> 20) : 0;
        g_dxvk_vram_mb = (g_ram_mb > 0 && g_ram_mb <= 6656) ? 512 : (g_ram_mb > 0 && g_ram_mb <= 8704) ? 1024 : 2048;
    }
    /* Image quality + unified-memory RAM tuning for Android. A dxvk.conf given for
     * development (DXVK_CONFIG_FILE) takes its place. */
    if (!getenv("DXVK_CONFIG_FILE")) {
        char cp[1100]; snprintf(cp, sizeof cp, "%s/dxvk-ac.conf", g_paths[2]);
        FILE *cf = fopen(cp, "w");
        if (cf) {
            /* Low keeps the game's sampler choices. DXVK otherwise upgrades
             * linear filtering to anisotropic filtering on every sampler. */
            const char *gfx = getenv("AC_GRAPHICS");
            if (!gfx || strcmp(gfx, "low") != 0)
                fprintf(cf, "d3d9.samplerAnisotropy = 16\n");
            fprintf(cf, "dxvk.numCompilerThreads = 2\n");
            fprintf(cf, "d3d9.maxAvailableMemory = %d\n", g_dxvk_vram_mb);
            if (g_ram_mb > 0 && g_ram_mb <= 6656) {
                fprintf(cf, "d3d9.evictManagedOnUnlock = True\n");
            }
            fclose(cf);
            setenv("DXVK_CONFIG_FILE", cp, 1);
        }
    }
    /* DXVK, OpenAL Soft and the C++ runtime report on stderr, which goes nowhere
     * on Android: keep it next to the runtime log. */
    { char ep[1100]; snprintf(ep, sizeof ep, "%s/stderr.log", g_paths[2]);
      if (freopen(ep, "w", stderr)) setvbuf(stderr, NULL, _IOLBF, 0); }
    tm_log_sink = log_sink;
    tm_status_sink = status_sink;
    rumble_init(env, c);
    tm_fatal_hook = fatal_hold;
    if (getenv("TM_TRACE")) tm_log_level = TM_LOG_TRACE;
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_signal; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGFPE, &sa, NULL);
    pthread_attr_t a; pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 256u << 20);
    pthread_t t; pthread_create(&t, &a, boot, NULL);
    pthread_attr_destroy(&a);
}

JNIEXPORT jstring JNICALL Java_ch_plum_ac2recomp_MainActivity_nativeStatus(JNIEnv *env, jclass c) {
    (void)c;
    pthread_mutex_lock(&g_mu);
    jstring r = (*env)->NewStringUTF(env, g_status);
    pthread_mutex_unlock(&g_mu);
    return r;
}

JNIEXPORT jstring JNICALL Java_ch_plum_ac2recomp_MainActivity_nativeLogTail(JNIEnv *env, jclass c) {
    (void)c;
    static char buf[TAIL_LINES * 258];
    pthread_mutex_lock(&g_mu);
    size_t k = 0;
    int start = g_tail_n > TAIL_LINES ? g_tail_n - TAIL_LINES : 0;
    for (int i = start; i < g_tail_n; i++) k += (size_t)snprintf(buf + k, sizeof buf - k, "%s\n", g_tail[i % TAIL_LINES]);
    buf[k] = 0;
    pthread_mutex_unlock(&g_mu);
    return (*env)->NewStringUTF(env, buf);
}

/* ---- presentation target + input ---- */
void ac_d3d9_set_window(void *window, int available); /* gfx/d3d9/d3d9_glue.cpp */
uint32_t tm_gfx_present_count(void);                /* gfx/d3d9/d3d9_glue.cpp */

JNIEXPORT void JNICALL Java_ch_plum_ac2recomp_MainActivity_nativeSetSurface(JNIEnv *env, jclass c, jobject surface) {
    (void)c;
    ANativeWindow *w = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    if (w) {
        int ww = ANativeWindow_getWidth(w), hh = ANativeWindow_getHeight(w);
        g_surf_w = ww; g_surf_h = hh;
        int rw = g_render_w > 0 ? g_render_w : ww;
        int rh = g_render_h > 0 ? g_render_h : hh;
        tm_user32_set_screen(rw, rh);
        tm_user32_set_fill(1);          /* the game window is the whole surface */
        __android_log_print(ANDROID_LOG_INFO, "AC2Recomp", "surface %dx%d (render %dx%d)", ww, hh, rw, rh);
        /* Ask for a steady 60 Hz (TM_REFRESH_HZ to change, 0 = leave it to the system):
         * in motion the game renders 60-75 frames per second on this class of device,
         * which a 120 Hz mode would show with uneven pacing. API 30+, looked up at run time. */
        int32_t (*set_rate)(ANativeWindow *, float, int8_t) = (int32_t (*)(ANativeWindow *, float, int8_t))dlsym(RTLD_DEFAULT, "ANativeWindow_setFrameRate");
        const char *hz = getenv("TM_REFRESH_HZ");
        float rate = hz && *hz ? (float)atof(hz) : 60.0f;
        if (set_rate && rate > 0) set_rate(w, rate, 0 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT */);
    }
    ac_d3d9_set_window(w, w != NULL);               /* the DXVK window glue takes its own reference */
    if (w) ANativeWindow_release(w);
}

JNIEXPORT jint JNICALL Java_ch_plum_ac2recomp_MainActivity_nativePresentCount(JNIEnv *env, jclass c) {
    (void)env; (void)c;
    return (jint)tm_gfx_present_count();
}

JNIEXPORT void JNICALL Java_ch_plum_ac2recomp_MainActivity_nativePad(JNIEnv *env, jclass c, jint index, jboolean connected, jint buttons, jint lt, jint rt, jint lx, jint ly, jint rx, jint ry) {
    (void)env; (void)c;
    tm_input_pad_slot(index, connected ? 1 : 0, (uint32_t)buttons, lt, rt, lx, ly, rx, ry);
}

/* Vibration: XInputSetState runs on a game thread; MainActivity.onRumble(slot, low, high)
   is called on it (attached to the VM once, detached when the thread ends). */
static JavaVM *g_vm;
static jclass g_activity_class;
static jmethodID g_on_rumble;
static pthread_key_t g_jni_key;
static void jni_detach(void *p) { (void)p; if (g_vm) (*g_vm)->DetachCurrentThread(g_vm); }
static void rumble_sink(int pad, int low, int high) {
    if (!g_vm || !g_on_rumble) return;
    JNIEnv *e = NULL;
    if ((*g_vm)->GetEnv(g_vm, (void **)&e, JNI_VERSION_1_6) != JNI_OK) {
        if ((*g_vm)->AttachCurrentThread(g_vm, &e, NULL) != JNI_OK) return;
        pthread_setspecific(g_jni_key, (void *)1);
    }
    (*e)->CallStaticVoidMethod(e, g_activity_class, g_on_rumble, pad, low, high);
    if ((*e)->ExceptionCheck(e)) (*e)->ExceptionClear(e);
}
static void rumble_init(JNIEnv *env, jclass c) {
    if (g_vm) return;
    (*env)->GetJavaVM(env, &g_vm);
    g_activity_class = (jclass)(*env)->NewGlobalRef(env, c);
    g_on_rumble = (*env)->GetStaticMethodID(env, c, "onRumble", "(III)V");
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); g_on_rumble = NULL; }
    pthread_key_create(&g_jni_key, jni_detach);
    tm_rumble_sink = rumble_sink;
}

void tm_gfx_set_max_fps(int fps);   /* gfx/d3d9/d3d9_glue.cpp */
JNIEXPORT void JNICALL Java_ch_plum_ac2recomp_MainActivity_nativeSetMaxFps(JNIEnv *env, jclass c, jint fps) {
    (void)env; (void)c;
    tm_gfx_set_max_fps(fps);
}

JNIEXPORT void JNICALL Java_ch_plum_ac2recomp_MainActivity_nativeMouse(JNIEnv *env, jclass c, jfloat nx, jfloat ny, jint buttons, jint wheel) {
    (void)env; (void)c;
    tm_input_mouse(nx, ny, buttons, wheel);
}

JNIEXPORT void JNICALL Java_ch_plum_ac2recomp_MainActivity_nativeKey(JNIEnv *env, jclass c, jint vk, jboolean down) {
    (void)env; (void)c;
    tm_input_key(vk, down ? 1 : 0);
}

/* Development switches (TM_WATCHDOG, TM_TRACE, DXVK_HUD, ...) passed as intent
 * extras: must be set before nativeStart. */
/* Activity paused / resumed: hold the game at its next frame and silence the audio
 * device, so the surface can be destroyed and replaced under a running game. */
void tm_wsi_pause(int paused, int wait_ms);
void tm_audio_pause(int paused);
JNIEXPORT void JNICALL Java_ch_plum_ac2recomp_MainActivity_nativePause(JNIEnv *env, jclass c, jboolean paused) {
    (void)env; (void)c;
    __android_log_print(ANDROID_LOG_INFO, "AC2Recomp", "%s", paused ? "pause" : "resume");
    tm_wsi_pause(paused ? 1 : 0, 500);
    tm_audio_pause(paused ? 1 : 0);
}

JNIEXPORT void JNICALL Java_ch_plum_ac2recomp_MainActivity_nativeSetEnv(JNIEnv *env, jclass c, jstring k, jstring v) {
    (void)c;
    const char *ks = (*env)->GetStringUTFChars(env, k, NULL), *vs = (*env)->GetStringUTFChars(env, v, NULL);
    setenv(ks, vs, 1);
    __android_log_print(ANDROID_LOG_INFO, "AC2Recomp", "env %s=%s", ks, vs);
    (*env)->ReleaseStringUTFChars(env, k, ks); (*env)->ReleaseStringUTFChars(env, v, vs);
}

JNIEXPORT jboolean JNICALL Java_ch_plum_ac2recomp_MainActivity_nativeIsLazyJit(JNIEnv *env, jclass c) {
    (void)env; (void)c;
#ifdef AC_LAZY_JIT
    return JNI_TRUE;
#else
    return JNI_FALSE;
#endif
}

JNIEXPORT jlongArray JNICALL Java_ch_plum_ac2recomp_MainActivity_nativeJitStats(JNIEnv *env, jclass c) {
    (void)c;
    jlong vals[2] = { 0, 0 };
#ifdef AC_LAZY_JIT
    uint64_t comp = 0, cached = 0;
    ac_jit_stats(&comp, &cached);
    vals[0] = (jlong)comp;
    vals[1] = (jlong)cached;
#endif
    jlongArray arr = (*env)->NewLongArray(env, 2);
    if (arr) (*env)->SetLongArrayRegion(env, arr, 0, 2, vals);
    return arr;
}

JNIEXPORT jint JNICALL Java_ch_plum_ac2recomp_MainActivity_nativeClearJitCache(JNIEnv *env, jclass c, jstring dir) {
    (void)c;
#ifdef AC_LAZY_JIT
    const char *ds = (*env)->GetStringUTFChars(env, dir, NULL);
    int n = ac_jit_clear_cache(ds);
    (*env)->ReleaseStringUTFChars(env, dir, ds);
    return (jint)n;
#else
    (void)env; (void)dir;
    return 0;
#endif
}
