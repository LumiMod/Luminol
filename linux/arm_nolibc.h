#ifndef ARM_NOLIBC_H
#define ARM_NOLIBC_H

/* ============================================================================
 * Minimal ARM EABI Linux Syscall Header (Zero glibc / Zero external deps)
 *
 * Allows compiling CPU3 Linux daemons (s5netd) directly with arm-none-eabi-gcc
 * into ~12 KB static ARMv7 Linux ELFs with zero glibc ABI version coupling.
 * Verified against Linux 3.18.18 ARM EABI (panasonic,pvc03v CPU3).
 * ============================================================================ */

#include <stdint.h>
#include <stddef.h>

/* ARM EABI syscall numbers (Linux 3.18) */
#define __NR_exit         1
#define __NR_fork         2
#define __NR_read         3
#define __NR_write        4
#define __NR_open         5
#define __NR_close        6
#define __NR_unlink       10
#define __NR_execve       11
#define __NR_lseek        19
#define __NR_getpid       20
#define __NR_kill         37
#define __NR_mkdir        39
#define __NR_ioctl        54
#define __NR_dup2         63
#define __NR_setsid       66
#define __NR_munmap       91
#define __NR_syslog       103
#define __NR_wait4        114
#define __NR_nanosleep    162
#define __NR_poll         168
#define __NR_rt_sigaction 174
#define __NR_mmap2        192
#define __NR_getdents64   217
#define __NR_fcntl64      221
#define __NR_clock_gettime 263
#define __NR_socket       281
#define __NR_bind         282
#define __NR_connect      283
#define __NR_listen       284
#define __NR_accept       285
#define __NR_getsockname  286
#define __NR_send         289
#define __NR_sendto       290
#define __NR_recvfrom     292
#define __NR_setsockopt   294
#define __NR_getsockopt   295
#define __NR_pipe2        359
#define __NR_recvmmsg     365
#define __NR_sendmmsg     374

/* Standard flags */
#define O_RDONLY          0
#define O_WRONLY          1
#define O_RDWR            2
#define O_CREAT           0x40
#define O_EXCL            0x80
#define O_NOCTTY          0x100
#define O_TRUNC           0x200
#define O_NONBLOCK        0x800
#define O_CLOEXEC         0x80000
#define O_SYNC            0x101000
#define SEEK_SET          0
#define SEEK_END          2
#define SYSLOG_ACTION_READ_ALL 3
#define SIGKILL           9
#define SIGTERM           15
#define SIGCHLD           17
#define WNOHANG           1

#define F_SETFD           2
#define F_GETFL           3
#define F_SETFL           4
#define FD_CLOEXEC        1

#define PROT_READ         1
#define PROT_WRITE        2
#define MAP_SHARED        1
#define MAP_PRIVATE       2
#define MAP_ANONYMOUS     0x20
#define MAP_FAILED        ((void *)-1)

#define AF_UNIX           1
#define AF_INET           2
#define SOCK_STREAM       1
#define SOCK_DGRAM        2
#define SOCK_CLOEXEC      0x80000
#define SOL_SOCKET        1
#define SO_REUSEADDR      2
#define SO_ERROR          4
#define SO_BROADCAST      6
#define SO_SNDBUF         7
#define SO_RCVBUF         8
#define SO_KEEPALIVE      9
#define SO_PRIORITY       12
#define IPPROTO_IP        0
#define IP_TOS            1
#define IPPROTO_TCP       6
#define TCP_NODELAY       1
#define TCP_KEEPIDLE      4
#define TCP_KEEPINTVL     5
#define TCP_KEEPCNT       6
#define TCP_QUICKACK      12
#define TCP_USER_TIMEOUT  18
#define MSG_DONTWAIT      0x0040
#define MSG_NOSIGNAL      0x4000
#define MSG_MORE          0x8000

#define POLLIN            0x0001
#define POLLOUT           0x0004
#define POLLERR           0x0008
#define POLLHUP           0x0010
#define POLLNVAL          0x0020

#define ENOENT            2
#define EAGAIN            11
#define EINTR             4
#define ENXIO             6
#define EBUSY             16
#define ENODEV            19
#define EINPROGRESS       115

#define SIOCGIFADDR       0x8915
#define SIOCGIFFLAGS      0x8913
#define IFF_UP            0x0001

struct linux_pollfd {
    int   fd;
    short events;
    short revents;
};

struct linux_sockaddr_in {
    uint16_t sin_family;
    uint16_t sin_port;
    uint32_t sin_addr;
    uint8_t  sin_zero[8];
};

struct linux_sockaddr_un {
    uint16_t sun_family;
    char     sun_path[108];
};

struct linux_ifreq {
    char    ifr_name[16];
    uint8_t ifr_data[24];
};

struct linux_timespec {
    int32_t tv_sec;
    int32_t tv_nsec;
};

struct linux_iovec {
    void    *iov_base;
    uint32_t iov_len;
};

struct linux_msghdr {
    void               *msg_name;
    uint32_t            msg_namelen;
    struct linux_iovec *msg_iov;
    uint32_t            msg_iovlen;
    void               *msg_control;
    uint32_t            msg_controllen;
    uint32_t            msg_flags;
};

struct linux_mmsghdr {
    struct linux_msghdr msg_hdr;
    uint32_t            msg_len;
};

static inline int32_t sys1(int nr, int32_t a1) {
    register int32_t r0 __asm__("r0") = a1;
    register int32_t r7 __asm__("r7") = nr;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r7) : "memory");
    return r0;
}

static inline int32_t sys2(int nr, int32_t a1, int32_t a2) {
    register int32_t r0 __asm__("r0") = a1;
    register int32_t r1 __asm__("r1") = a2;
    register int32_t r7 __asm__("r7") = nr;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r7) : "memory");
    return r0;
}

static inline int32_t sys3(int nr, int32_t a1, int32_t a2, int32_t a3) {
    register int32_t r0 __asm__("r0") = a1;
    register int32_t r1 __asm__("r1") = a2;
    register int32_t r2 __asm__("r2") = a3;
    register int32_t r7 __asm__("r7") = nr;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
    return r0;
}

static inline int32_t sys4(int nr, int32_t a1, int32_t a2, int32_t a3, int32_t a4) {
    register int32_t r0 __asm__("r0") = a1;
    register int32_t r1 __asm__("r1") = a2;
    register int32_t r2 __asm__("r2") = a3;
    register int32_t r3 __asm__("r3") = a4;
    register int32_t r7 __asm__("r7") = nr;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r7) : "memory");
    return r0;
}

static inline int32_t sys5(int nr, int32_t a1, int32_t a2, int32_t a3, int32_t a4, int32_t a5) {
    register int32_t r0 __asm__("r0") = a1;
    register int32_t r1 __asm__("r1") = a2;
    register int32_t r2 __asm__("r2") = a3;
    register int32_t r3 __asm__("r3") = a4;
    register int32_t r4 __asm__("r4") = a5;
    register int32_t r7 __asm__("r7") = nr;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r7) : "memory");
    return r0;
}

static inline int32_t sys6(int nr, int32_t a1, int32_t a2, int32_t a3, int32_t a4, int32_t a5, int32_t a6) {
    register int32_t r0 __asm__("r0") = a1;
    register int32_t r1 __asm__("r1") = a2;
    register int32_t r2 __asm__("r2") = a3;
    register int32_t r3 __asm__("r3") = a4;
    register int32_t r4 __asm__("r4") = a5;
    register int32_t r5 __asm__("r5") = a6;
    register int32_t r7 __asm__("r7") = nr;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r7) : "memory");
    return r0;
}

static inline __attribute__((noreturn)) void sys_exit(int code) { (void)sys1(__NR_exit, code); for (;;) {} }
static inline int32_t sys_fork(void) { return sys1(__NR_fork, 0); }
static inline int32_t sys_execve(const char *path, char *const argv[], char *const envp[]) {
    return sys3(__NR_execve, (int32_t)(uintptr_t)path, (int32_t)(uintptr_t)argv, (int32_t)(uintptr_t)envp);
}
static inline int32_t sys_wait4(int32_t pid, int32_t *status, int32_t opts, void *rusage) {
    return sys4(__NR_wait4, pid, (int32_t)(uintptr_t)status, opts, (int32_t)(uintptr_t)rusage);
}
static inline int32_t sys_open(const char *path, int flags, int mode) { return sys3(__NR_open, (int32_t)(uintptr_t)path, flags, mode); }
static inline int32_t sys_close(int fd) { return sys1(__NR_close, fd); }
static inline int32_t sys_lseek(int fd, int32_t off, int whence) { return sys3(__NR_lseek, fd, off, whence); }
static inline int32_t sys_syslog(int type, char *buf, int len) { return sys3(__NR_syslog, type, (int32_t)(uintptr_t)buf, len); }
static inline int32_t sys_unlink(const char *path) { return sys1(__NR_unlink, (int32_t)(uintptr_t)path); }
static inline int32_t sys_getpid(void) { return sys1(__NR_getpid, 0); }
static inline int32_t sys_mkdir(const char *path, int mode) { return sys2(__NR_mkdir, (int32_t)(uintptr_t)path, mode); }
static inline int32_t sys_kill(int32_t pid, int sig) { return sys2(__NR_kill, pid, sig); }
static inline int32_t sys_read(int fd, void *buf, uint32_t n) { return sys3(__NR_read, fd, (int32_t)(uintptr_t)buf, (int32_t)n); }
static inline int32_t sys_write(int fd, const void *buf, uint32_t n) { return sys3(__NR_write, fd, (int32_t)(uintptr_t)buf, (int32_t)n); }
static inline int32_t sys_ioctl(int fd, uint32_t req, void *arg) { return sys3(__NR_ioctl, fd, (int32_t)req, (int32_t)(uintptr_t)arg); }
static inline int32_t sys_dup2(int oldfd, int newfd) { return sys2(__NR_dup2, oldfd, newfd); }
static inline int32_t sys_setsid(void) { return sys1(__NR_setsid, 0); }
static inline int32_t sys_fcntl(int fd, int cmd, int arg) { return sys3(__NR_fcntl64, fd, cmd, arg); }
static inline int32_t sys_getdents64(int fd, void *dirp, uint32_t count) {
    return sys3(__NR_getdents64, fd, (int32_t)(uintptr_t)dirp, (int32_t)count);
}
static inline int32_t sys_pipe2(int fds[2], int flags) { return sys2(__NR_pipe2, (int32_t)(uintptr_t)fds, flags); }
static inline int32_t sys_poll(struct linux_pollfd *fds, uint32_t nfds, int timeout_ms) { return sys3(__NR_poll, (int32_t)(uintptr_t)fds, (int32_t)nfds, timeout_ms); }
static inline int32_t sys_munmap(void *addr, uint32_t len) { return sys2(__NR_munmap, (int32_t)(uintptr_t)addr, (int32_t)len); }
static inline void *sys_mmap_phys(uint32_t len, int prot, int flags, int fd, uint32_t phys_addr) {
    int32_t r = sys6(__NR_mmap2, 0, (int32_t)len, prot, flags, fd, (int32_t)(phys_addr >> 12));
    if (r < 0 && r > -4096) return MAP_FAILED;
    return (void *)(uintptr_t)(uint32_t)r;
}
static inline void *sys_mmap_anon(uint32_t len) {
    int32_t r = sys6(__NR_mmap2, 0, (int32_t)len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (r < 0 && r > -4096) return MAP_FAILED;
    return (void *)(uintptr_t)(uint32_t)r;
}
static inline int32_t sys_socket(int dom, int type, int proto) { return sys3(__NR_socket, dom, type, proto); }
static inline int32_t sys_bind(int fd, const void *addr, uint32_t len) { return sys3(__NR_bind, fd, (int32_t)(uintptr_t)addr, (int32_t)len); }
static inline int32_t sys_listen(int fd, int backlog) { return sys2(__NR_listen, fd, backlog); }
static inline int32_t sys_accept(int fd, void *addr, uint32_t *len) { return sys3(__NR_accept, fd, (int32_t)(uintptr_t)addr, (int32_t)(uintptr_t)len); }
static inline int32_t sys_getsockname(int fd, void *addr, uint32_t *len) { return sys3(__NR_getsockname, fd, (int32_t)(uintptr_t)addr, (int32_t)(uintptr_t)len); }
static inline int32_t sys_connect(int fd, const void *addr, uint32_t len) { return sys3(__NR_connect, fd, (int32_t)(uintptr_t)addr, (int32_t)len); }
static inline int32_t sys_setsockopt(int fd, int lvl, int opt, const void *val, uint32_t len) {
    return sys5(__NR_setsockopt, fd, lvl, opt, (int32_t)(uintptr_t)val, (int32_t)len);
}
static inline int32_t sys_getsockopt(int fd, int lvl, int opt, void *val, uint32_t *len) {
    return sys5(__NR_getsockopt, fd, lvl, opt, (int32_t)(uintptr_t)val, (int32_t)(uintptr_t)len);
}
static inline int32_t sys_send(int fd, const void *buf, uint32_t n, int flags) {
    return sys4(__NR_send, fd, (int32_t)(uintptr_t)buf, (int32_t)n, flags);
}
struct linux_sigaction {
    void     (*sa_handler)(int);
    uint32_t sa_flags;
    void     (*sa_restorer)(void);
    uint32_t sa_mask[2];
};
static inline int32_t sys_rt_sigaction(int sig, const struct linux_sigaction *act) {
    return sys4(__NR_rt_sigaction, sig, (int32_t)(uintptr_t)act, 0, 8);
}
static inline int32_t sys_sendto(int fd, const void *buf, uint32_t n, int flags,
                                 const void *dest_addr, uint32_t addrlen) {
    return sys6(__NR_sendto, fd, (int32_t)(uintptr_t)buf, (int32_t)n, flags,
                (int32_t)(uintptr_t)dest_addr, (int32_t)addrlen);
}
static inline int32_t sys_recvfrom(int fd, void *buf, uint32_t n, int flags,
                                   void *src_addr, uint32_t *addrlen) {
    return sys6(__NR_recvfrom, fd, (int32_t)(uintptr_t)buf, (int32_t)n, flags,
                (int32_t)(uintptr_t)src_addr, (int32_t)(uintptr_t)addrlen);
}
static inline int32_t sys_sendmmsg(int fd, struct linux_mmsghdr *msgvec, uint32_t vlen, int flags) {
    return sys4(__NR_sendmmsg, fd, (int32_t)(uintptr_t)msgvec, (int32_t)vlen, flags);
}
static inline int32_t sys_recvmmsg(int fd, struct linux_mmsghdr *msgvec, uint32_t vlen,
                                   int flags, struct linux_timespec *timeout) {
    return sys5(__NR_recvmmsg, fd, (int32_t)(uintptr_t)msgvec, (int32_t)vlen, flags,
                (int32_t)(uintptr_t)timeout);
}
static inline void sys_sleep_ms(uint32_t ms) {
    struct linux_timespec ts;
    ts.tv_sec  = (int32_t)(ms / 1000u);
    ts.tv_nsec = (int32_t)((ms % 1000u) * 1000000u);
    (void)sys2(__NR_nanosleep, (int32_t)(uintptr_t)&ts, 0);
}
static inline uint32_t sys_mono_ms(void) {
    struct linux_timespec ts;
    ts.tv_sec = 0; ts.tv_nsec = 0;
    (void)sys2(__NR_clock_gettime, 1 /* CLOCK_MONOTONIC */, (int32_t)(uintptr_t)&ts);
    return (uint32_t)ts.tv_sec * 1000u + (uint32_t)(ts.tv_nsec / 1000000);
}

static inline uint16_t htons16(uint16_t v) { return (uint16_t)((v << 8) | (v >> 8)); }

#endif /* ARM_NOLIBC_H */
