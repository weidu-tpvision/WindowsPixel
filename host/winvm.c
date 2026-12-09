/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "winvm.h"

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <TargetConditionals.h>
#include <os/lock.h>
#include <pthread/qos.h>
#else
#include <sched.h>
#endif
#if defined(__APPLE__) || defined(__ANDROID__)
#include "audio_mac.h"
#endif
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

#include "dispatch.h"
#include "net_slirp.h"
#include "share.h"

static HvMachine m;
static HvCpu cpus[HV_MAX_CPUS];
static pthread_t sec_threads[HV_MAX_CPUS];
static int sec_started[HV_MAX_CPUS];
static int ncpus = 1;
static HvWinVirt board;
static HvDisk disk0 = {.fd = -1};
static HvDisk disk1 = {.fd = -1};
static int net_on;
static int share_on;
static int vm_created;
static _Atomic int stop_requested;
static pthread_t kicker_tid, cpu0_tid;
static int kicker_started, cpu0_started;

#ifdef __APPLE__
static os_unfair_lock display_lock = OS_UNFAIR_LOCK_INIT;
static CFTypeRef display_layer;
#else
static pthread_mutex_t display_lock = PTHREAD_MUTEX_INITIALIZER;
static void *display_layer;
#endif
static int display_layer_set;
static _Atomic(HvFbDisplay *) display_fb;

static void (*exit_cb)(int reason);

int hv_winvm_share_up(void) { return share_on; }
HvMachine *hv_winvm_machine(void) { return &m; }
HvWinVirt *hv_winvm_board(void) { return &board; }

const char *hv_winvm_reason_name(int r) {
    switch (r) {
    case HV_EXIT_HALT: return "halt";
    case HV_EXIT_WFI: return "wfi with nothing to wake it";
    case HV_EXIT_UNSUPPORTED: return "unsupported instruction";
    case HV_EXIT_FAULT_LOOP: return "fault loop on exception vector";
    default: return "other";
    }
}

static void board_poll(void) {
    if (net_on) hv_net_poll();
}

static int fail(char *err, size_t n, const char *msg) {
    if (err && n) snprintf(err, n, "%s", msg);
    return -1;
}

#ifndef __ANDROID__
static struct sigaction prior_ill, prior_bus, prior_segv;
static int sig_handlers_installed;
static void on_ill(int sig, siginfo_t *info, void *ctx) {
    ucontext_t *uc = ctx;
#ifdef __APPLE__
    uint64_t pc = uc->uc_mcontext->__ss.__pc;
#else
    uint64_t pc = uc->uc_mcontext.pc;
#endif
    uint64_t rx = (uint64_t)(uintptr_t)m.jit.base;
    uint64_t size = (uint64_t)m.jit.capacity * 4;
    int in_rx = pc >= rx && pc < rx + size;
    if (sig == SIGILL || in_rx) {
        fprintf(stderr, "winvm: signal %d in JIT: host_pc=%llx (rx=%llx +%lld) addr=%p\n",
                sig, (unsigned long long)pc, (unsigned long long)rx, (long long)(pc - rx), info->si_addr);
        for (int i = 0; i < ncpus; i++) {
            fprintf(stderr, "  cpu %d: guest_pc=%llx el=%u sctlr=%llx\n",
                    i, (unsigned long long)cpus[i].pc, cpus[i].el, (unsigned long long)cpus[i].sctlr_el1);
        }
        fflush(stderr);
    }
    struct sigaction *prior = sig == SIGILL ? &prior_ill : sig == SIGBUS ? &prior_bus : &prior_segv;
    sigaction(sig, prior, NULL);
}
#endif

static void prepare_cpu_thread(int cpu_idx) {
    static _Alignas(16) uint8_t altstacks[HV_MAX_CPUS][1u << 16];
    static __thread int done;
    if (done) return;
    done = 1;
    if (cpu_idx >= 0 && cpu_idx < HV_MAX_CPUS) {
        stack_t ss = {.ss_sp = altstacks[cpu_idx], .ss_size = sizeof altstacks[0], .ss_flags = 0};
        sigaltstack(&ss, NULL);
    }
    sigset_t set;
    sigfillset(&set);
    sigdelset(&set, SIGSEGV);
    sigdelset(&set, SIGBUS);
    sigdelset(&set, SIGILL);
    sigdelset(&set, SIGTRAP);
    sigdelset(&set, SIGFPE);
    pthread_sigmask(SIG_BLOCK, &set, NULL);

#ifdef __APPLE__
    const char *q = getenv("HV_QOS");
#if TARGET_OS_IPHONE
    /* Schedule guest vCPUs on P-cores while staying strictly below UI (USER_INTERACTIVE) */
    qos_class_t c = QOS_CLASS_USER_INITIATED;
#else
    qos_class_t c = QOS_CLASS_USER_INTERACTIVE;
#endif
    if (q && !strcmp(q, "ui")) c = QOS_CLASS_USER_INTERACTIVE;
    else if (q && !strcmp(q, "init")) c = QOS_CLASS_USER_INITIATED;
    else if (q && !strcmp(q, "default")) c = QOS_CLASS_DEFAULT;
    if (c != QOS_CLASS_DEFAULT) pthread_set_qos_class_self_np(c, 0);
#elif defined(__ANDROID__)
    /* On Tensor G4 (1x X4 + 3x A720 + 4x A520), keep vCPU threads off the in-order A520 efficiency cores (0..3). */
    long nprocs = sysconf(_SC_NPROCESSORS_CONF);
    if (nprocs >= 8 && !getenv("HV_NO_PIN")) {
        cpu_set_t cpuset;
        CPU_ZERO(&cpuset);
        for (int c = 4; c < nprocs && c < 8; c++) CPU_SET(c, &cpuset);
        sched_setaffinity(0, sizeof(cpuset), &cpuset);
    }
#endif
}

void hv_winvm_set_display_layer(void *layer) {
#ifdef __APPLE__
    CFTypeRef retained = layer ? CFRetain(layer) : NULL;
    os_unfair_lock_lock(&display_lock);
    CFTypeRef previous = display_layer;
    display_layer = retained;
    display_layer_set = 1;
    HvFbDisplay *fb = atomic_load_explicit(&display_fb, memory_order_acquire);
    if (fb) hv_fb_metal_set_layer(fb, layer);
    os_unfair_lock_unlock(&display_lock);
    if (previous) CFRelease(previous);
#else
    pthread_mutex_lock(&display_lock);
    display_layer = layer;
    display_layer_set = 1;
    pthread_mutex_unlock(&display_lock);
#endif
}

static void display_lock_acquire(void) {
#ifdef __APPLE__
    os_unfair_lock_lock(&display_lock);
#else
    pthread_mutex_lock(&display_lock);
#endif
}

static void display_lock_release(void) {
#ifdef __APPLE__
    os_unfair_lock_unlock(&display_lock);
#else
    pthread_mutex_unlock(&display_lock);
#endif
}

int hv_winvm_display_size(uint32_t *w, uint32_t *h) {
    display_lock_acquire();
    HvFbDisplay *fb = atomic_load_explicit(&display_fb, memory_order_acquire);
    const uint8_t *px = NULL;
    uint32_t fw = 0, fh = 0, st = 0;
    int rc = fb ? hv_fb_display_get_frame(fb, &px, &fw, &fh, &st) : -1;
    display_lock_release();
    if (rc != 0) return -1;
    if (w) *w = fw;
    if (h) *h = fh;
    return 0;
}

int hv_winvm_copy_frame_bgrx(uint8_t **buf, size_t *cap, uint32_t *w, uint32_t *h) {
    if (!buf || !cap || !w || !h) return -1;
    display_lock_acquire();
    HvFbDisplay *fb = atomic_load_explicit(&display_fb, memory_order_acquire);
    if (!fb) {
        display_lock_release();
        return -1;
    }
    pthread_mutex_lock(&fb->mu);
    if (!fb->active || !fb->fb_host || !fb->width || !fb->height) {
        pthread_mutex_unlock(&fb->mu);
        display_lock_release();
        return -1;
    }
    uint32_t fw = fb->width, fh = fb->height, st = fb->stride;
    size_t need = (size_t)fw * fh * 4;
    if (*cap < need) {
        uint8_t *nb = realloc(*buf, need);
        if (!nb) {
            pthread_mutex_unlock(&fb->mu);
            display_lock_release();
            return -1;
        }
        *buf = nb;
        *cap = need;
    }
    for (uint32_t y = 0; y < fh; y++) {
        memcpy(*buf + (size_t)y * fw * 4, fb->fb_host + (size_t)y * st, (size_t)fw * 4);
    }
    pthread_mutex_unlock(&fb->mu);
    display_lock_release();
    *w = fw;
    *h = fh;
    return 0;
}

uint64_t hv_winvm_display_frames(void) {
    display_lock_acquire();
    HvFbDisplay *fb = atomic_load_explicit(&display_fb, memory_order_acquire);
#ifdef __APPLE__
    uint64_t n = fb ? hv_fb_metal_frames(fb) : 0;
#elif defined(__ANDROID__)
    (void)fb;
    uint64_t n = hv_fb_android_frames();
#else
    uint64_t n = (fb && fb->active) ? 1 : 0;
#endif
    display_lock_release();
    return n;
}

int hv_winvm_save_png(const char *path) {
    display_lock_acquire();
    HvFbDisplay *fb = atomic_load_explicit(&display_fb, memory_order_acquire);
    int rc = fb ? hv_fb_save_png(fb, path) : -1;
    display_lock_release();
    return rc;
}

int hv_winvm_create(const HvWinVmConfig *c, char *err, size_t errlen) {
    if (!c || !c->code_fd || !c->vars_fd)
        return fail(err, errlen, "UEFI firmware (code.fd) and NVRAM (vars.fd) are required.");

    atomic_store(&stop_requested, 0);

#ifndef __ANDROID__
    /* Do not override SIGSEGV/SIGBUS on Android: ART's libsigchain owns SIGSEGV for implicit Java
       null/stack checks, and debuggerd captures native crash tombstones. On standalone hosts, install
       once so a second hv_winvm_create() never overwrites prior_* with on_ill itself. */
    if (!sig_handlers_installed) {
        struct sigaction ill = {.sa_flags = SA_SIGINFO | SA_ONSTACK};
        ill.sa_sigaction = on_ill;
        sigaction(SIGILL, &ill, &prior_ill);
        sigaction(SIGBUS, &ill, &prior_bus);
        sigaction(SIGSEGV, &ill, &prior_segv);
        sig_handlers_installed = 1;
    }
#endif
    signal(SIGPIPE, SIG_IGN);

    HvDisk *d0_ptr = NULL, *d1_ptr = NULL;
    const char *why = NULL;
    int machine_up = 0;
    if (c->disk0 && *c->disk0) {
        if (hv_disk_open(&disk0, c->disk0, 0, 0) != 0) {
            why = "Cannot open primary NVMe disk image (missing, locked, or un-unpacked .hvsparse?).";
            goto fail_out;
        }
        d0_ptr = &disk0;
    }
    if (c->disk1 && *c->disk1) {
        if (hv_disk_open(&disk1, c->disk1, 0, 1) != 0) {
            why = "Cannot open secondary/installer disk image.";
            goto fail_out;
        }
        d1_ptr = &disk1;
    }

    size_t jit = c->jit_bytes ? c->jit_bytes : ((size_t)768 << 20);
    int r = c->jit_rx ? hv_machine_init_jit(&m, c->jit_rx, c->jit_rw, jit) : hv_machine_init(&m, jit);
    machine_up = 1; /* even a partial init is safe to hv_machine_free */
    if (r != 0) {
        why = "Cannot initialize ARM64 JIT region (is JIT active?).";
        goto fail_out;
    }

    /* Default to durable fsync on guest FLUSH (HV_FLUSH=0) on all platforms including mobile.
     * Callers must explicitly opt into deferred flushes (defer_flush=1) or set HV_FLUSH. */
    if (!getenv("HV_FLUSH")) {
        hv_knob[HV_K_FLUSH] = c->defer_flush ? 1 : 0;
    }

    m.log = c->log;
    m.stats_interval = c->stats_interval;
    if (getenv("HV_SLOW_MEM")) m.slow_mem = 1;
    ncpus = c->ncpus < 1 ? 1 : c->ncpus > HV_MAX_CPUS ? HV_MAX_CPUS : c->ncpus;
    m.big_lock_on = ncpus > 1 && getenv("HV_BIG_LOCK") != NULL;

    uint64_t ram_bytes = (c->ram_mb ? c->ram_mb : 4096ULL) << 20;
    static const uint8_t mac[6] = {0x02, 0x57, 0x49, 0x4e, 0x00, 0x01};
    if (hv_winvirt_create(&board, &m, cpus, ncpus, ram_bytes, c->prealloc_ram, c->code_fd, c->vars_fd,
                          d0_ptr, d1_ptr, mac, c->enable_sound) != 0) {
        hv_winvirt_destroy(&board); /* frees whatever it got to; NULL members are fine */
        why = "Cannot create virtual ARM64 Windows board (insufficient RAM or missing firmware).";
        goto fail_out;
    }
    hv_winvirt_reset_cpu(&board);

    share_on = 0;
    if (c->share_dir && *c->share_dir && c->share_sock && *c->share_sock) {
        if (hv_share_start(c->share_dir, c->share_sock, NULL) == 0) {
            hv_net_set_share_socket(c->share_sock);
            share_on = 1;
        }
    }
    if (board.net && !c->no_net) {
        if (hv_net_attach(&m, board.net) == 0) net_on = 1;
        else fprintf(stderr, "winvm: user-mode SLIRP networking unavailable\n");
    }
#if defined(__APPLE__) || defined(__ANDROID__)
    if (board.hda && c->enable_sound) hv_audio_attach_hda(board.hda);
#endif
    board.poll = board_poll;

#ifdef __APPLE__
    os_unfair_lock_lock(&display_lock);
    if (display_layer_set && board.fb) hv_fb_metal_set_layer(board.fb, (void *)display_layer);
    atomic_store_explicit(&display_fb, board.fb, memory_order_release);
    os_unfair_lock_unlock(&display_lock);
#else
    pthread_mutex_lock(&display_lock);
    atomic_store_explicit(&display_fb, board.fb, memory_order_release);
    pthread_mutex_unlock(&display_lock);
#endif

    vm_created = 1;
    return 0;

fail_out:
    /* Leave nothing behind: a leaked disk fd keeps its exclusive flock, so every retry in this
       process (the Android app) would then fail to open the disk. */
    if (machine_up) hv_machine_free(&m);
    memset(&m, 0, sizeof m);
    if (disk1.fd >= 0) hv_disk_close(&disk1);
    if (disk0.fd >= 0) hv_disk_close(&disk0);
    return fail(err, errlen, why);
}

static void *kicker_thread(void *unused) {
    (void)unused;
    while (!atomic_load_explicit(&stop_requested, memory_order_relaxed)) {
#if (defined(__APPLE__) && TARGET_OS_IPHONE) || defined(__ANDROID__)
        usleep(2500);
#else
        usleep(1000);
#endif
        hv_machine_kick_all(&m);
    }
    return NULL;
}

static void *secondary_thread(void *arg) {
    HvCpu *c = arg;
    prepare_cpu_thread((int)c->index);
    int r = hv_run(c);
    if (!c->halted) {
        fprintf(stderr, "winvm: cpu %u stopped (%s) at pc=%llx el=%u\n",
                c->index, hv_winvm_reason_name(r), (unsigned long long)c->pc, c->el);
    }
    return NULL;
}

static void join_secondaries(void);

static int spawn_secondaries(void) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return -1;
    pthread_attr_setstacksize(&attr, 8u << 20);
    int rc = 0;
    for (int i = 1; i < ncpus; i++) {
        sec_started[i] = 0;
        if (pthread_create(&sec_threads[i], &attr, secondary_thread, &cpus[i]) != 0) {
            fprintf(stderr, "winvm: failed to spawn secondary vCPU %d thread\n", i);
            rc = -1;
            break;
        }
        sec_started[i] = 1;
    }
    pthread_attr_destroy(&attr);
    if (rc != 0) join_secondaries();
    return rc;
}

static void join_secondaries(void) {
    for (int i = 1; i < ncpus; i++) {
        cpus[i].halted = 1;
        hv_cpu_wake(&cpus[i]);
    }
    hv_machine_kick_all(&m);
    for (int i = 1; i < ncpus; i++) {
        if (sec_started[i]) {
            pthread_join(sec_threads[i], NULL);
            sec_started[i] = 0;
        }
    }
}

void hv_winvm_flush_disks(void) {
    if (disk0.fd >= 0) hv_disk_sync(&disk0);
}

int hv_winvm_run_cpu0(void) {
    prepare_cpu_thread(0);
    for (;;) {
        int r = hv_run(&cpus[0]);
        hv_winvm_flush_disks();
        /* PSCI SYSTEM_RESET sets halted == 2: perform warm reboot without tearing down RAM/JIT! */
        if (cpus[0].halted == 2 && !atomic_load(&stop_requested)) {
            fprintf(stderr, "winvm: guest requested PSCI SYSTEM_RESET — rebooting...\n");
            join_secondaries();
            /* Reset GIC, ITS, PCIe, and pflash state for warm reboot */
            if (board.gic) {
                pthread_mutex_lock(&board.gic->mu);
                board.gic->ctlr = 0;
                memset(board.gic->enabled, 0, sizeof board.gic->enabled);
                memset(board.gic->latch, 0, sizeof board.gic->latch);
                memset(board.gic->level, 0, sizeof board.gic->level);
                memset(board.gic->active, 0, sizeof board.gic->active);
                memset(board.gic->spi_on, 0, sizeof board.gic->spi_on);
                for (int c = 0; c < HV_MAX_CPUS; c++) {
                    memset(&board.gic->cpu[c], 0, sizeof board.gic->cpu[c]);
                    board.gic->cpu[c].waker = 6;
                    for (int q = 0; q < 16; q++) board.gic->cpu[c].edge[q] = 1;
                    m.percpu[c].irq_line = 0;
                    m.percpu[c].fiq_line = 0;
                }
                pthread_mutex_unlock(&board.gic->mu);
            }
            hv_gicv3_its_reset(board.its);
            hv_pcie_reset(board.pcie);
            if (board.flash1) {
                board.flash1->cmd = 0xff;
                board.flash1->wcycle = 0;
                board.flash1->status = 0x80;
            }
            if (board.fb) board.fb->active = 0;
            hv_winvirt_reset_cpu(&board);
            m.flush_pending = 1;
            if (spawn_secondaries() != 0) {
                fprintf(stderr, "winvm: failed to respawn secondary vCPUs on warm reboot\n");
                return HV_EXIT_HALT;
            }
            continue;
        }
        return r;
    }
}

static void *cpu0_thread(void *unused) {
    (void)unused;
    int r = hv_winvm_run_cpu0();
    atomic_store(&stop_requested, 1);
    join_secondaries();
    if (exit_cb) exit_cb(r);
    return NULL;
}

int hv_winvm_start(int spawn_cpu0, void (*on_exit)(int reason)) {
    if (!vm_created) return -1;
    atomic_store(&stop_requested, 0);
    exit_cb = on_exit;
    if (spawn_secondaries() != 0) goto fail_start;
    if (pthread_create(&kicker_tid, NULL, kicker_thread, NULL) != 0) {
        fprintf(stderr, "winvm: failed to spawn timer kicker thread\n");
        goto fail_start;
    }
    kicker_started = 1;
    if (spawn_cpu0) {
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) != 0) goto fail_start;
        pthread_attr_setstacksize(&attr, 8u << 20);
        int rc = pthread_create(&cpu0_tid, &attr, cpu0_thread, NULL);
        pthread_attr_destroy(&attr);
        if (rc != 0) {
            fprintf(stderr, "winvm: failed to spawn vCPU 0 thread\n");
            goto fail_start;
        }
        cpu0_started = 1;
    }
    return 0;

fail_start:
    atomic_store(&stop_requested, 1);
    join_secondaries();
    if (kicker_started) {
        pthread_join(kicker_tid, NULL);
        kicker_started = 0;
    }
    exit_cb = NULL;
    return -1;
}

void hv_winvm_stop(void) {
    atomic_store(&stop_requested, 1);
    if (!vm_created) return; /* nothing running, or already destroyed: the machine may be freed */
#if defined(__APPLE__) || defined(__ANDROID__)
    hv_audio_shutdown();
#endif
#ifdef __ANDROID__
    hv_fb_android_shutdown();
#endif
    for (int i = 0; i < ncpus; i++) cpus[i].halted = 3;
    hv_machine_kick_all(&m);
    for (int i = 0; i < ncpus; i++) hv_cpu_wake(&cpus[i]);
    hv_winvm_flush_disks();
}

void hv_winvm_destroy(void) {
    hv_winvm_stop();
    if (cpu0_started) {
        pthread_join(cpu0_tid, NULL);
        cpu0_started = 0;
    } else if (vm_created) {
        join_secondaries();
    }
    if (kicker_started) {
        pthread_join(kicker_tid, NULL);
        kicker_started = 0;
    }
    display_lock_acquire();
    atomic_store_explicit(&display_fb, NULL, memory_order_release);
    display_lock_release();
    if (net_on) {
        hv_net_detach();
        net_on = 0;
    }
    if (vm_created) {
#if defined(__APPLE__) || defined(__ANDROID__)
        hv_audio_shutdown(); /* again, now that no vCPU can restart a stream: its callbacks point at board.hda */
#endif
        hv_winvirt_destroy(&board);
        hv_machine_free(&m);
        memset(&m, 0, sizeof m);
        if (disk0.fd >= 0) { hv_disk_close(&disk0); disk0.fd = -1; }
        if (disk1.fd >= 0) { hv_disk_close(&disk1); disk1.fd = -1; }
        vm_created = 0;
    }
}

void hv_winvm_power_button(void) {
    hv_winvirt_power_button(&board);
}

void hv_winvm_key_hid(uint8_t usage, int down) {
    if (board.usb) hv_xhci_key(board.usb, usage, down);
}

void hv_winvm_key_linux(uint16_t code, int down) {
    if (board.usb) hv_xhci_key_linux(board.usb, code, down);
}

void hv_winvm_tablet(double x_norm, double y_norm, uint8_t buttons, int8_t wheel) {
    if (!board.usb) return;
    if (x_norm < 0.0) x_norm = 0.0;
    if (x_norm > 1.0) x_norm = 1.0;
    if (y_norm < 0.0) y_norm = 0.0;
    if (y_norm > 1.0) y_norm = 1.0;
    int ax = (int)(x_norm * 32767.0 + 0.5);
    int ay = (int)(y_norm * 32767.0 + 0.5);
    hv_xhci_tablet(board.usb, ax, ay, buttons, wheel);
}

void hv_winvm_send_ctrl_alt_del(void) {
    if (!board.usb) return;
    /* Left Ctrl (0xe0), Left Alt (0xe2), Delete (0x4c) */
    hv_xhci_key(board.usb, 0xe0, 1);
    hv_xhci_key(board.usb, 0xe2, 1);
    hv_xhci_key(board.usb, 0x4c, 1);
    hv_xhci_key(board.usb, 0x4c, 0);
    hv_xhci_key(board.usb, 0xe2, 0);
    hv_xhci_key(board.usb, 0xe0, 0);
}

void hv_winvm_usb_stats(int *kbd_ready, int *tab_ready, uint64_t *delivered) {
    HvXhci *x = board.usb;
    if (!x) {
        if (kbd_ready) *kbd_ready = 0;
        if (tab_ready) *tab_ready = 0;
        if (delivered) *delivered = 0;
        return;
    }
    pthread_mutex_lock(&x->mu);
    int ks = x->kbd_slot;
    int ts = x->tab_slot;
    if (kbd_ready) *kbd_ready = (ks >= 1 && ks <= HV_XHCI_SLOTS && x->slots[ks].ep_running[3]) ? 1 : 0;
    if (tab_ready) *tab_ready = (ts >= 1 && ts <= HV_XHCI_SLOTS && x->slots[ts].ep_running[3]) ? 1 : 0;
    if (delivered) *delivered = x->delivered;
    pthread_mutex_unlock(&x->mu);
}

void hv_winvm_engine_stats(uint64_t *jit_used_bytes, uint64_t *jit_cap_bytes,
                           uint64_t *jit_full_flushes, uint64_t *wfi_ticks) {
    if (jit_used_bytes) *jit_used_bytes = (uint64_t)m.jit.used * 4ull;
    if (jit_cap_bytes) *jit_cap_bytes = (uint64_t)m.jit.capacity * 4ull;
    if (jit_full_flushes) *jit_full_flushes = m.stats.flush_full;
    if (wfi_ticks) *wfi_ticks = m.stats.wfi_ticks;
}
