/* ============================================================================
 * s5ldr — Pure 1-Op CPU3 Linux Stage-1 Loader for Panasonic Lumix DC-S5
 *
 * Permanently resident in [30] rootfs1 (/usr/pvc/bin/s5ldr + /etc/init.d/S99-s5ldr).
 * Zero glibc dependency (compiled via arm-none-eabi-gcc + raw ARM EABI syscalls).
 *
 * Strictly 1 operation:
 *   1. Publishes ready marker "C3LD" @ 0x879FFFFC and status=0 @ 0x879FFFF8,
 *      then sleeps at 0% CPU in sys_poll({/dev/icc2, self-pipe}, -1) (0 open /dev/mem, 0 tmp files).
 *   2. On 16-byte S5Cpu3BootMsg { "C3LD", phys_addr, size, crc32 }:
 *        - Validates strict DRAM physical whitelist, then single-fetch streams via
 *          private 4 KiB bounce buffer to /tmp/s5_c3 (0700) while validating ELF32
 *          ARM static soft-float header (>=1 PT_LOAD, 0 PT_DYNAMIC/PT_INTERP) and
 *          accumulating IEEE 802.3 CRC32 (zero TOCTOU), unlinking on any error.
 *        - Forks, resets SIGTERM/SIGCHLD to SIG_DFL, closes FDs 3..63, execve("/tmp/s5_c3")
 *          directly (no shell), and supervises child via self-pipe + WNOHANG wait4 (0% CPU).
 *        - On child exit, unlinks /tmp/s5_c3, drains stale /dev/icc2 doorbells BEFORE
 *          publishing exit/signal status to 0x879FFFF8, and returns to sleep.
 * ============================================================================ */

#include <stdint.h>
#include "arm_nolibc.h"
#include "s5_cpu3_abi.h"

#define S5_C3_TMP_PATH "/tmp/s5_c3"

static volatile int s_sigterm      = 0;
static int          s_sig_pipe[2]  = { -1, -1 };
static uint8_t      s_io_buf[4096] __attribute__((aligned(4)));

static void on_sigterm(int sig) {
    (void)sig;
    s_sigterm = 1;
    if (s_sig_pipe[1] >= 0) {
        uint8_t b = 'T';
        (void)sys_write(s_sig_pipe[1], &b, 1u);
    }
}

static void on_sigchld(int sig) {
    (void)sig;
    if (s_sig_pipe[1] >= 0) {
        uint8_t b = 'C';
        (void)sys_write(s_sig_pipe[1], &b, 1u);
    }
}

static void drain_sig_pipe(void) {
    if (s_sig_pipe[0] < 0) return;
    uint8_t tmp[64];
    for (int i = 0; i < 16; ++i) {
        int32_t n = sys_read(s_sig_pipe[0], tmp, (uint32_t)sizeof(tmp));
        if (n < (int32_t)sizeof(tmp)) break;
    }
}

static inline void dmb_sy(void) {
    __asm__ volatile("dmb sy" ::: "memory");
}

static void k_memset(void *dst, int c, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    while (n--) *p++ = (uint8_t)c;
}

static int k_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0') ? 1 : 0;
}

static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint32_t crc32_ieee_update(uint32_t c, const uint8_t *data, uint32_t len) {
    static const uint32_t LUT[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu
    };
    uint32_t i = 0u;
    if (((uintptr_t)data & 3u) == 0u) {
        const uint32_t *w = (const uint32_t *)(const void *)data;
        uint32_t nwords = len >> 2;
        for (uint32_t k = 0u; k < nwords; ++k) {
            uint32_t v = w[k];
            for (int b = 0; b < 4; ++b) {
                c ^= (v & 0xFFu);
                c = (c >> 4) ^ LUT[c & 0xFu];
                c = (c >> 4) ^ LUT[c & 0xFu];
                v >>= 8;
            }
        }
        i = nwords << 2;
    }
    for (; i < len; ++i) {
        c ^= data[i];
        c = (c >> 4) ^ LUT[c & 0xFu];
        c = (c >> 4) ^ LUT[c & 0xFu];
    }
    return c;
}

static void publish_state(int set_status, int32_t status, int set_marker, uint32_t marker) {
    int fd = sys_open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC, 0);
    if (fd < 0) return;
    uint32_t page_phys = S5_C3_STATE_PHYS & ~4095u;
    void *pg = sys_mmap_phys(4096u, PROT_READ | PROT_WRITE, MAP_SHARED, fd, page_phys);
    if (pg != MAP_FAILED) {
        volatile uint8_t *base = (volatile uint8_t *)pg;
        if (set_status) {
            *(volatile int32_t *)(base + (S5_C3_STATUS_PHYS - page_phys)) = status;
            dmb_sy();
        }
        if (set_marker) {
            *(volatile uint32_t *)(base + (S5_C3_MARKER_PHYS - page_phys)) = marker;
            dmb_sy();
        }
        (void)sys_munmap(pg, 4096u);
    }
    (void)sys_close(fd);
}

static void publish_status(int32_t status) {
    publish_state(1, status, 0, 0u);
}

static int validate_elf32_arm_static(const uint8_t *buf, uint32_t buf_len, uint32_t total_size) {
    if (total_size < 52u || buf_len < 52u) return 0;
    if (buf[0] != 0x7Fu || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F') return 0;
    if (buf[4] != 1u || buf[5] != 1u || buf[6] != 1u) return 0; /* ELF32, LE, EV_CURRENT */
    if (rd_u16(buf + 16u) != 2u) return 0;                      /* ET_EXEC */
    if (rd_u16(buf + 18u) != 40u) return 0;                     /* EM_ARM */
    if (rd_u32(buf + 20u) != 1u) return 0;                      /* e_version == 1 */
    if (rd_u32(buf + 36u) != 0x05000200u) return 0;             /* EABI v5 soft-float */

    uint32_t e_phoff     = rd_u32(buf + 28u);
    uint16_t e_phentsize = rd_u16(buf + 42u);
    uint16_t e_phnum     = rd_u16(buf + 44u);
    if (e_phentsize < 32u || e_phnum == 0u) return 0;

    uint32_t ph_total = (uint32_t)e_phentsize * (uint32_t)e_phnum;
    if (e_phoff > total_size || ph_total > total_size - e_phoff) return 0;
    if (e_phoff > buf_len || ph_total > buf_len - e_phoff) return 0;

    int has_load = 0;
    for (uint32_t i = 0u; i < (uint32_t)e_phnum; ++i) {
        uint32_t p_type = rd_u32(buf + e_phoff + i * (uint32_t)e_phentsize);
        if (p_type == 1u) has_load = 1;             /* Require >= 1 PT_LOAD */
        if (p_type == 2u || p_type == 3u) return 0; /* Reject PT_DYNAMIC / PT_INTERP */
    }
    return has_load;
}

static void copy_from_iomem(uint8_t *dst, const volatile uint8_t *src, uint32_t len) {
    uint32_t i = 0u;
    if ((((uintptr_t)dst | (uintptr_t)src) & 3u) == 0u) {
        uint32_t *dw = (uint32_t *)(void *)dst;
        const volatile uint32_t *sw = (const volatile uint32_t *)(const volatile void *)src;
        uint32_t nwords = len >> 2;
        for (uint32_t w = 0u; w < nwords; ++w) dw[w] = sw[w];
        i = nwords << 2;
    }
    for (; i < len; ++i) dst[i] = src[i];
}

/* Single-fetch TOCTOU-free staging: each byte is read ONCE from /dev/mem into private
 * s_io_buf, validated (ELF32 + phdrs on chunk 0), CRC32-accumulated, and written to
 * /tmp/s5_c3. Returns 0 on success or S5_C3_ERR_{ELF,CRC,IO} on failure (unlinks tmp). */
static int stage_and_verify_elf(const uint8_t *elf, uint32_t size, uint32_t expected_crc) {
    uint32_t first_chunk = size;
    if (first_chunk > (uint32_t)sizeof(s_io_buf)) first_chunk = (uint32_t)sizeof(s_io_buf);
    copy_from_iomem(s_io_buf, elf, first_chunk);

    if (!validate_elf32_arm_static(s_io_buf, first_chunk, size)) {
        return S5_C3_ERR_ELF;
    }

    (void)sys_unlink(S5_C3_TMP_PATH);
    int out_fd = sys_open(S5_C3_TMP_PATH, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0700);
    if (out_fd < 0) return S5_C3_ERR_IO;

    uint32_t crc = 0xFFFFFFFFu;
    uint32_t pos = 0u;
    int err = 0;
    while (pos < size) {
        if (s_sigterm) { err = S5_C3_ERR_IO; break; }
        uint32_t chunk = size - pos;
        if (chunk > (uint32_t)sizeof(s_io_buf)) chunk = (uint32_t)sizeof(s_io_buf);
        if (pos > 0u) copy_from_iomem(s_io_buf, elf + pos, chunk);
        crc = crc32_ieee_update(crc, s_io_buf, chunk);
        uint32_t off = 0u;
        while (off < chunk) {
            int32_t n = sys_write(out_fd, s_io_buf + off, chunk - off);
            if (n > 0) {
                off += (uint32_t)n;
            } else if (n == -EINTR) {
                if (s_sigterm) { err = S5_C3_ERR_IO; break; }
            } else {
                err = S5_C3_ERR_IO;
                break;
            }
        }
        if (err < 0) break;
        pos += chunk;
    }
    (void)sys_close(out_fd);

    if (err < 0) {
        (void)sys_unlink(S5_C3_TMP_PATH);
        return err;
    }
    if ((~crc) != expected_crc) {
        (void)sys_unlink(S5_C3_TMP_PATH);
        return S5_C3_ERR_CRC;
    }
    return 0;
}

static void handle_boot_msg(int icc_fd, const S5Cpu3BootMsg *msg) {
    /* 1. Strict size, alignment, overflow, and physical DRAM whitelist check */
    if (msg->size < 52u || msg->size > S5_C3_ELF_MAX_SIZE ||
        !s5_c3_phys_range_allowed(msg->phys_addr, msg->size)) {
        publish_status(S5_C3_ERR_RANGE);
        return;
    }

    /* 2. Read-only /dev/mem mapping of the staged ELF */
    int mem_fd = sys_open("/dev/mem", O_RDONLY | O_SYNC | O_CLOEXEC, 0);
    if (mem_fd < 0) {
        publish_status(S5_C3_ERR_MEM);
        return;
    }
    uint32_t page_phys = msg->phys_addr & ~4095u;
    uint32_t page_off  = msg->phys_addr - page_phys;
    uint32_t map_len   = (page_off + msg->size + 4095u) & ~4095u;
    void *v = sys_mmap_phys(map_len, PROT_READ, MAP_SHARED, mem_fd, page_phys);
    if (v == MAP_FAILED) {
        (void)sys_close(mem_fd);
        publish_status(S5_C3_ERR_MEM);
        return;
    }

    const uint8_t *elf = (const uint8_t *)v + page_off;
    dmb_sy();

    /* 3. Single-fetch ELF validation + CRC32 + /tmp/s5_c3 staging, then release /dev/mem */
    int stage_rc = stage_and_verify_elf(elf, msg->size, msg->crc32);
    (void)sys_munmap(v, map_len);
    (void)sys_close(mem_fd);
    if (stage_rc < 0) {
        if (!s_sigterm) publish_status(stage_rc);
        return;
    }
    if (s_sigterm) {
        (void)sys_unlink(S5_C3_TMP_PATH);
        return;
    }

    /* 4. Publish RUNNING before fork() so single-core child cannot set linux_ready=1 while IDLE */
    publish_status(S5_C3_ST_RUNNING);

    /* Fork + reset signals + close FDs 3..63 + direct execve (zero shell) + self-pipe supervision */
    int32_t pid = sys_fork();
    if (pid < 0) {
        (void)sys_unlink(S5_C3_TMP_PATH);
        publish_status(S5_C3_ERR_FORK);
        return;
    }
    if (pid == 0) {
        struct linux_sigaction dfl;
        k_memset(&dfl, 0, (uint32_t)sizeof(dfl));
        dfl.sa_handler = (void (*)(int))0; /* SIG_DFL */
        (void)sys_rt_sigaction(SIGTERM, &dfl);
        (void)sys_rt_sigaction(SIGCHLD, &dfl);
        if (s_sigterm) sys_exit(0);
        for (int fd = 3; fd < 64; ++fd) (void)sys_close(fd);
        char *argv[2];
        argv[0] = S5_C3_TMP_PATH;
        argv[1] = 0;
        char *envp[2];
        envp[0] = "PATH=/sbin:/usr/sbin:/bin:/usr/bin:/usr/pvc/bin";
        envp[1] = 0;
        (void)sys_execve(S5_C3_TMP_PATH, argv, envp);
        sys_exit(127);
    }

    int32_t wstatus = 0;
    int reaped = 0;
    int term_sent = 0;
    uint32_t term_t0_ms = 0u;
    uint32_t term_last_ms = 0u;
    for (;;) {
        int32_t r = sys_wait4(pid, &wstatus, WNOHANG, 0);
        if (r == pid) { reaped = 1; break; }
        if (r < 0 && r != -EINTR) break;

        if (s_sigterm) {
            uint32_t now_ms = sys_mono_ms();
            if (!term_sent) {
                (void)sys_kill(pid, SIGTERM);
                term_sent = 1;
                term_t0_ms = now_ms;
                term_last_ms = now_ms;
            } else if ((now_ms - term_last_ms) >= 500u) {
                /* Re-signal periodically in case SIGTERM raced fork()/execve() startup */
                (void)sys_kill(pid, SIGTERM);
                term_last_ms = now_ms;
            }
        }
        /* Allow up to 6.0 s for s5netd graceful teardown (s5_sae rmmod + netdevstop + umount) */
        if (term_sent && (sys_mono_ms() - term_t0_ms) >= 6000u) {
            (void)sys_kill(pid, SIGKILL);
            while (sys_wait4(pid, &wstatus, 0, 0) == -EINTR) {}
            reaped = 1;
            break;
        }

        if (s_sig_pipe[0] >= 0) {
            struct linux_pollfd pfd_sig;
            pfd_sig.fd = s_sig_pipe[0];
            pfd_sig.events = POLLIN;
            pfd_sig.revents = 0;
            (void)sys_poll(&pfd_sig, 1u, term_sent ? 50 : -1);
            drain_sig_pipe();
        } else {
            sys_sleep_ms(50u);
        }
    }

    (void)sys_unlink(S5_C3_TMP_PATH);

    /* 5. Drain stale /dev/icc2 doorbells BEFORE publishing final_st so a fresh
     *    RTOS doorbell sent after observing status != RUNNING is never eaten. */
    for (int d = 0; d < 16; ++d) {
        S5Cpu3BootMsg stale;
        if (sys_read(icc_fd, &stale, (uint32_t)sizeof(stale)) < (int32_t)sizeof(stale))
            break;
    }

    int32_t final_st;
    if (!reaped) {
        final_st = S5_C3_ERR_FORK;
    } else {
        int32_t sig = wstatus & 0x7F;
        int32_t code = (wstatus >> 8) & 0xFF;
        if (sig != 0) {
            final_st = S5_C3_ERR_SIG_BASE - sig;
        } else if (code == 0) {
            final_st = S5_C3_ST_IDLE;
        } else {
            final_st = S5_C3_ERR_EXIT_BASE - code;
        }
    }
    publish_status(final_st);
}

static void __attribute__((noreturn, used)) s5ldr_main(const uint32_t *sp_args) {
    /* Fast-exit helper for S99-s5ldr stop polling when /usr/pvc/bin/myMsleep is absent */
    uint32_t argc = sp_args ? sp_args[0] : 0u;
    if (argc >= 3u) {
        const char *arg1 = (const char *)(uintptr_t)sp_args[2];
        const char *arg2 = (const char *)(uintptr_t)sp_args[3];
        if (k_streq(arg1, "--msleep") && arg2) {
            uint32_t ms = 0u;
            for (const char *p = arg2; *p >= '0' && *p <= '9'; ++p) {
                ms = ms * 10u + (uint32_t)(*p - '0');
                if (ms >= 5000u) { ms = 5000u; break; }
            }
            if (ms > 0u) sys_sleep_ms(ms);
            sys_exit(0);
        }
    }

    if (sys_pipe2(s_sig_pipe, O_NONBLOCK | O_CLOEXEC) < 0) {
        s_sig_pipe[0] = -1;
        s_sig_pipe[1] = -1;
    }

    struct linux_sigaction sa;
    k_memset(&sa, 0, (uint32_t)sizeof(sa));
    sa.sa_handler = on_sigterm;
    sa.sa_flags = 0u; /* No SA_RESTART */
    (void)sys_rt_sigaction(SIGTERM, &sa);

    sa.sa_handler = on_sigchld;
    sa.sa_flags = 0u;
    (void)sys_rt_sigaction(SIGCHLD, &sa);

    int icc_fd = -1;
    while (icc_fd < 0 && !s_sigterm) {
        icc_fd = sys_open(S5_C3_ICC_DEV_PATH, O_RDWR | O_CLOEXEC, 0);
        if (icc_fd < 0) {
            if (s_sig_pipe[0] >= 0) {
                struct linux_pollfd spfd;
                spfd.fd = s_sig_pipe[0];
                spfd.events = POLLIN;
                spfd.revents = 0;
                (void)sys_poll(&spfd, 1u, 500);
                drain_sig_pipe();
            } else {
                sys_sleep_ms(500u);
            }
        }
    }
    if (icc_fd < 0) {
        if (s_sig_pipe[1] >= 0) { int wfd = s_sig_pipe[1]; s_sig_pipe[1] = -1; (void)sys_close(wfd); }
        if (s_sig_pipe[0] >= 0) { int rfd = s_sig_pipe[0]; s_sig_pipe[0] = -1; (void)sys_close(rfd); }
        sys_exit(0);
    }

    /* Non-blocking /dev/icc2 reads paired with blocking sys_poll({icc_fd, s_sig_pipe[0]}, -1):
     * 0% CPU idle, 0 lost-SIGTERM window, and reads can never stall on shutdown. */
    int32_t zero_timeout = 0;
    (void)sys_ioctl(icc_fd, S5_C3_ICC_IOCTL_TIMEOUT, &zero_timeout);

    /* Reclaim any leftover /tmp/s5_c3 from an abrupt prior SIGKILL before entering sleep */
    (void)sys_unlink(S5_C3_TMP_PATH);

    /* Publish status=IDLE first, then marker="C3LD" */
    publish_state(1, S5_C3_ST_IDLE, 1, S5_C3_MAGIC);

    while (!s_sigterm) {
        struct linux_pollfd pfds[2];
        pfds[0].fd = icc_fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = s_sig_pipe[0];
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;

        int32_t pr = sys_poll(pfds, 2u, -1);
        if (pfds[1].revents & POLLIN) {
            drain_sig_pipe();
        }
        if (s_sigterm) break;
        if (pr < 0) {
            if (pr != -EINTR) sys_sleep_ms(200u);
            continue;
        }
        if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            sys_sleep_ms(200u);
            continue;
        }
        if (pfds[0].revents & POLLIN) {
            S5Cpu3BootMsg msg;
            int32_t n = sys_read(icc_fd, &msg, (uint32_t)sizeof(msg));
            if (n == (int32_t)sizeof(msg) && msg.magic == S5_C3_MAGIC) {
                handle_boot_msg(icc_fd, &msg);
            }
        }
    }

    /* Clear boot marker on clean shutdown so stale marker never persists across reboot */
    publish_state(0, 0, 1, 0u);
    (void)sys_close(icc_fd);
    if (s_sig_pipe[1] >= 0) { int wfd = s_sig_pipe[1]; s_sig_pipe[1] = -1; (void)sys_close(wfd); }
    if (s_sig_pipe[0] >= 0) { int rfd = s_sig_pipe[0]; s_sig_pipe[0] = -1; (void)sys_close(rfd); }
    sys_exit(0);
}

void __attribute__((naked, noreturn)) _start(void) {
    __asm__ volatile(
        "mov r0, sp\n\t"
        "bic sp, sp, #7\n\t"
        "bl  s5ldr_main\n\t"
    );
}
