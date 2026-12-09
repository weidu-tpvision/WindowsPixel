/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * winvm_jni.c — JNI bridge between the Android Kotlin/Compose UI and libwinvm.
 */
#include <android/log.h>
#include <android/native_window_jni.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fb_display.h"
#include "hvsparse.h"
#include "share.h"
#include "winvm.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "winvm-jni", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "winvm-jni", __VA_ARGS__)

/* g_op_mu serializes whole start/stop/unpack operations (held for seconds: never taken on the UI thread).
   g_life_mu is short: it guards g_surface_win, g_display_live, and the g_vm_live / g_active_calls
   gate so concurrent JNI input, power-button, and background disk-flush calls drain cleanly before
   hv_winvm_destroy() frees the board, USB mutexes, or closes disk fds. */
static pthread_mutex_t g_op_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_life_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_drain_cv = PTHREAD_COND_INITIALIZER;
static ANativeWindow *g_surface_win = NULL;
static atomic_int g_vm_running = 0;
static atomic_int g_unpack_permille = -1; /* -1 when idle, 0..1000 while unpacking .hvsparse */
static int g_display_live = 0; /* under g_life_mu: board.fb is valid to show */
static int g_vm_live = 0;      /* under g_life_mu: VM board & disks are valid for concurrent JNI calls */
static int g_active_calls = 0; /* under g_life_mu: in-flight JNI calls using board/disks */

static int vm_call_enter(void) {
    pthread_mutex_lock(&g_life_mu);
    if (!g_vm_live) {
        pthread_mutex_unlock(&g_life_mu);
        return 0;
    }
    g_active_calls++;
    pthread_mutex_unlock(&g_life_mu);
    return 1;
}

static void vm_call_leave(void) {
    pthread_mutex_lock(&g_life_mu);
    g_active_calls--;
    if (g_active_calls == 0 && !g_vm_live) {
        pthread_cond_broadcast(&g_drain_cv);
    }
    pthread_mutex_unlock(&g_life_mu);
}

static void vm_gate_and_drain(void) {
    pthread_mutex_lock(&g_life_mu);
    g_display_live = 0;
    g_vm_live = 0;
    atomic_store(&g_vm_running, 0);
    while (g_active_calls > 0) {
        pthread_cond_wait(&g_drain_cv, &g_life_mu);
    }
    pthread_mutex_unlock(&g_life_mu);
}

static void fsync_parent_dir(const char *path) {
    const char *slash = strrchr(path, '/');
    int dirfd = -1;
    if (!slash) {
        dirfd = open(".", O_RDONLY | O_DIRECTORY);
    } else if (slash == path) {
        dirfd = open("/", O_RDONLY | O_DIRECTORY);
    } else {
        size_t n = (size_t)(slash - path);
        char *dir = malloc(n + 1);
        if (dir) {
            memcpy(dir, path, n);
            dir[n] = '\0';
            dirfd = open(dir, O_RDONLY | O_DIRECTORY);
            free(dir);
        }
    }
    if (dirfd >= 0) {
        int sr;
        do { sr = fsync(dirfd); } while (sr == -1 && errno == EINTR);
        close(dirfd);
    }
}

static const char *get_utf(JNIEnv *env, jstring s) {
    return s ? (*env)->GetStringUTFChars(env, s, NULL) : NULL; /* NULL on OOM too (exception pending) */
}

static void on_vm_exit(int reason) {
    LOGI("VM exited with reason=%d (%s)", reason, hv_winvm_reason_name(reason));
    atomic_store(&g_vm_running, 0);
}

JNIEXPORT jstring JNICALL
Java_com_winpixel_app_WinVmBridge_nativeStartVm(
    JNIEnv *env, jclass clazz,
    jstring j_code_fd, jstring j_vars_fd,
    jstring j_disk0, jstring j_disk1,
    jstring j_share_dir, jstring j_share_sock,
    jint cpus, jint ram_mb, jboolean sound, jboolean no_net, jboolean defer_flush) {
    (void)clazz;
    pthread_mutex_lock(&g_op_mu);
    if (atomic_load(&g_vm_running)) {
        pthread_mutex_unlock(&g_op_mu);
        return (*env)->NewStringUTF(env, "VM is already running.");
    }
    /* Clean up any previous VM instance that exited on its own before recreating. */
    vm_gate_and_drain();
    hv_winvm_destroy();

    const char *code_fd = get_utf(env, j_code_fd);
    const char *vars_fd = get_utf(env, j_vars_fd);
    const char *disk0 = get_utf(env, j_disk0);
    const char *disk1 = get_utf(env, j_disk1);
    const char *share_dir = get_utf(env, j_share_dir);
    const char *share_sock = get_utf(env, j_share_sock);

    HvWinVmConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.code_fd = code_fd;
    cfg.vars_fd = vars_fd;
    cfg.disk0 = disk0;
    cfg.disk1 = (disk1 && disk1[0]) ? disk1 : NULL;
    cfg.share_dir = (share_dir && share_dir[0]) ? share_dir : NULL;
    cfg.share_sock = (share_sock && share_sock[0]) ? share_sock : NULL;
    cfg.ncpus = cpus > 0 ? (int)cpus : 4;
    cfg.ram_mb = ram_mb > 0 ? (uint64_t)ram_mb : 4096;
    cfg.jit_bytes = 256u << 20;
    cfg.no_net = no_net ? 1 : 0;
    cfg.enable_sound = sound ? 1 : 0;
    cfg.defer_flush = defer_flush ? 1 : 0;

    char err[512] = {0};
    int rc = hv_winvm_create(&cfg, err, sizeof err);

    if (code_fd) (*env)->ReleaseStringUTFChars(env, j_code_fd, code_fd);
    if (vars_fd) (*env)->ReleaseStringUTFChars(env, j_vars_fd, vars_fd);
    if (disk0) (*env)->ReleaseStringUTFChars(env, j_disk0, disk0);
    if (disk1) (*env)->ReleaseStringUTFChars(env, j_disk1, disk1);
    if (share_dir) (*env)->ReleaseStringUTFChars(env, j_share_dir, share_dir);
    if (share_sock) (*env)->ReleaseStringUTFChars(env, j_share_sock, share_sock);

    if (rc != 0) {
        pthread_mutex_unlock(&g_op_mu);
        LOGE("hv_winvm_create failed: %s", err);
        return (*env)->NewStringUTF(env, err[0] ? err : "hv_winvm_create failed");
    }

    pthread_mutex_lock(&g_life_mu);
    HvWinVirt *b = hv_winvm_board();
    g_display_live = 1;
    g_vm_live = 1;
    if (b && b->fb && g_surface_win) hv_fb_android_set_window(b->fb, g_surface_win);
    atomic_store(&g_vm_running, 1);
    pthread_mutex_unlock(&g_life_mu);

    if (hv_winvm_start(1, on_vm_exit) != 0) {
        LOGE("hv_winvm_start failed: could not launch vCPU or timer threads");
        vm_gate_and_drain();
        hv_winvm_destroy();
        pthread_mutex_unlock(&g_op_mu);
        return (*env)->NewStringUTF(env, "Failed to launch VM vCPU or timer threads.");
    }
    pthread_mutex_unlock(&g_op_mu);
    LOGI("VM started (%d vCPUs, %llu MB RAM, defer_flush=%d)", cfg.ncpus, (unsigned long long)cfg.ram_mb, cfg.defer_flush);
    return NULL;
}

JNIEXPORT void JNICALL
Java_com_winpixel_app_WinVmBridge_nativeStopVm(JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    pthread_mutex_lock(&g_op_mu); /* a second Stop waits, then finds nothing to destroy */
    vm_gate_and_drain();
    hv_winvm_destroy();
    pthread_mutex_unlock(&g_op_mu);
}

static void unpack_progress_cb(uint64_t done, uint64_t total, void *opaque) {
    (void)opaque;
    int p = total ? (int)((done * 1000ull) / total) : 0;
    if (p < 0) p = 0;
    if (p > 1000) p = 1000;
    atomic_store(&g_unpack_permille, p);
}

JNIEXPORT void JNICALL
Java_com_winpixel_app_WinVmBridge_nativeFlushDisks(JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    if (!vm_call_enter()) return;
    hv_winvm_flush_disks();
    vm_call_leave();
}

JNIEXPORT jint JNICALL
Java_com_winpixel_app_WinVmBridge_nativeUnpackProgress(JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    return (jint)atomic_load(&g_unpack_permille);
}

JNIEXPORT jstring JNICALL
Java_com_winpixel_app_WinVmBridge_nativeUnpackSparse(
    JNIEnv *env, jclass clazz, jstring j_src, jstring j_dst, jboolean delete_src) {
    (void)clazz;
    pthread_mutex_lock(&g_op_mu);
    if (atomic_load(&g_vm_running)) {
        pthread_mutex_unlock(&g_op_mu);
        return (*env)->NewStringUTF(env, "Cannot unpack while VM is running.");
    }
    const char *src = get_utf(env, j_src);
    const char *dst = get_utf(env, j_dst);
    if (!src || !dst) {
        if (src) (*env)->ReleaseStringUTFChars(env, j_src, src);
        if (dst) (*env)->ReleaseStringUTFChars(env, j_dst, dst);
        pthread_mutex_unlock(&g_op_mu);
        return (*env)->NewStringUTF(env, "Invalid sparse/destination path.");
    }
    size_t tlen = strlen(dst) + 16;
    char *tmp = malloc(tlen);
    if (!tmp) {
        (*env)->ReleaseStringUTFChars(env, j_src, src);
        (*env)->ReleaseStringUTFChars(env, j_dst, dst);
        pthread_mutex_unlock(&g_op_mu);
        return (*env)->NewStringUTF(env, "Out of memory.");
    }
    snprintf(tmp, tlen, "%s.unpacking", dst);
    unlink(tmp);
    atomic_store(&g_unpack_permille, 0);
    LOGI("Unpacking %s -> %s", src, dst);
    int rc = hv_sparse_unpack(src, tmp, unpack_progress_cb, NULL);
    if (rc == 0) {
        /* Publish atomically via rename() without unlinking any existing dst first. */
        if (rename(tmp, dst) == 0) {
            fsync_parent_dir(dst);
            if (delete_src) unlink(src);
            atomic_store(&g_unpack_permille, 1000);
        } else {
            rc = -1;
        }
    }
    if (rc != 0) unlink(tmp);
    atomic_store(&g_unpack_permille, -1);
    free(tmp);
    (*env)->ReleaseStringUTFChars(env, j_src, src);
    (*env)->ReleaseStringUTFChars(env, j_dst, dst);
    pthread_mutex_unlock(&g_op_mu);
    if (rc != 0) {
        LOGE("hv_sparse_unpack failed");
        return (*env)->NewStringUTF(env, "Failed to unpack windows11.hvsparse (check free storage space).");
    }
    return NULL;
}

JNIEXPORT void JNICALL
Java_com_winpixel_app_WinVmBridge_nativePowerButton(JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    if (!vm_call_enter()) return;
    hv_winvm_power_button();
    vm_call_leave();
}

JNIEXPORT void JNICALL
Java_com_winpixel_app_WinVmBridge_nativeSetSurface(JNIEnv *env, jclass clazz, jobject surface) {
    (void)clazz;
    pthread_mutex_lock(&g_life_mu);
    if (g_surface_win) {
        ANativeWindow_release(g_surface_win);
        g_surface_win = NULL;
    }
    if (surface) {
        g_surface_win = ANativeWindow_fromSurface(env, surface);
    }
    HvWinVirt *b = g_display_live ? hv_winvm_board() : NULL;
    hv_fb_android_set_window(b ? b->fb : NULL, g_surface_win);
    pthread_mutex_unlock(&g_life_mu);
}

JNIEXPORT void JNICALL
Java_com_winpixel_app_WinVmBridge_nativeTabletEvent(
    JNIEnv *env, jclass clazz, jdouble x_norm, jdouble y_norm, jint buttons, jint wheel) {
    (void)env;
    (void)clazz;
    if (!vm_call_enter()) return;
    hv_winvm_tablet(x_norm, y_norm, (uint8_t)(buttons & 0xff), (int8_t)wheel);
    vm_call_leave();
}

JNIEXPORT void JNICALL
Java_com_winpixel_app_WinVmBridge_nativeKeyHid(JNIEnv *env, jclass clazz, jint usage, jboolean down) {
    (void)env;
    (void)clazz;
    if (!vm_call_enter()) return;
    hv_winvm_key_hid((uint8_t)(usage & 0xff), down ? 1 : 0);
    vm_call_leave();
}

JNIEXPORT void JNICALL
Java_com_winpixel_app_WinVmBridge_nativeKeyLinux(JNIEnv *env, jclass clazz, jint code, jboolean down) {
    (void)env;
    (void)clazz;
    if (!vm_call_enter()) return;
    hv_winvm_key_linux((uint16_t)(code & 0xffff), down ? 1 : 0);
    vm_call_leave();
}

JNIEXPORT void JNICALL
Java_com_winpixel_app_WinVmBridge_nativeSendCtrlAltDel(JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    if (!vm_call_enter()) return;
    hv_winvm_send_ctrl_alt_del();
    vm_call_leave();
}

JNIEXPORT jboolean JNICALL
Java_com_winpixel_app_WinVmBridge_nativeIsRunning(JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    return atomic_load(&g_vm_running) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jintArray JNICALL
Java_com_winpixel_app_WinVmBridge_nativeDisplaySize(JNIEnv *env, jclass clazz) {
    (void)clazz;
    uint32_t w = 800, h = 600;
    hv_winvm_display_size(&w, &h);
    jintArray arr = (*env)->NewIntArray(env, 2);
    if (arr) {
        jint vals[2] = {(jint)w, (jint)h};
        (*env)->SetIntArrayRegion(env, arr, 0, 2, vals);
    }
    return arr;
}

JNIEXPORT jstring JNICALL
Java_com_winpixel_app_WinVmBridge_nativePollOpenUrl(JNIEnv *env, jclass clazz) {
    (void)clazz;
    char *url = hv_share_take_open_url();
    if (!url) return NULL;
    jstring res = (*env)->NewStringUTF(env, url);
    free(url);
    return res;
}
