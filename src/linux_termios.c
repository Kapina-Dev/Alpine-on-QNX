#include "linuxemu.h"
#include "guest_fd.h"
#include "guest_pid.h"
#include "linux_netif.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <termios.h>
#include <unistd.h>

#define LINUX_TCGETS 0x5401u
#define LINUX_TCSETS 0x5402u
#define LINUX_TCSETSW 0x5403u
#define LINUX_TCSETSF 0x5404u
#define LINUX_TIOCSCTTY 0x540eu
#define LINUX_TIOCGPGRP 0x540fu
#define LINUX_TIOCSPGRP 0x5410u
#define LINUX_TIOCGWINSZ 0x5413u
#define LINUX_TIOCSWINSZ 0x5414u
#define LINUX_TIOCGSID 0x5429u
#define LINUX_FIONREAD 0x541bu
#define LINUX_FIONBIO 0x5421u
#define LINUX_FIOASYNC 0x5452u
#define LINUX_TIOCGPTN 0x80045430u
#define LINUX_TIOCSPTLCK 0x40045431u
#define LINUX_EOPNOTSUPP 95
#define QNX_DISABLED_CHARACTER 0xffu
/* Not in the QNX headers; the BSD _IOW('f', 125, int), which the QNX
   socket stack accepts (docs/FINDINGS.md, "QNX socket async I/O"). */
#ifndef FIOASYNC
#define FIOASYNC 0x8004667du
#endif
#define GUEST_PAGE 4096u

struct linux_termios {
    uint32_t input, output, control, local;
    unsigned char line;
    unsigned char characters[19];
};

static const unsigned char linux_cc[] =
    { VINTR, VQUIT, VERASE, VKILL, VEOF, VTIME, VMIN, VSWTCH, VSTART,
      VSTOP, VSUSP, VEOL, VREPRINT, VDISCARD, VWERASE, VLNEXT, VEOL2 };

static uint32_t speed_to_linux(speed_t speed)
{
    static const speed_t rates[] = { B0, B50, B75, B110, B134, B150, B200,
        B300, B600, B1200, B1800, B2400, B4800, B9600, B19200, B38400 };
    unsigned i;
    for (i = 0; i != ARRAY_COUNT(rates); ++i)
        if (speed == rates[i]) return i;
    if (speed == B57600) return 0x1001;
    if (speed == B115200) return 0x1002;
    return 15;
}

static int linux_to_speed(uint32_t control, speed_t *speed)
{
    static const speed_t rates[] = { B0, B50, B75, B110, B134, B150, B200,
        B300, B600, B1200, B1800, B2400, B4800, B9600, B19200, B38400 };
    uint32_t encoded = control & 0x100fu;
    if (encoded < ARRAY_COUNT(rates)) { *speed = rates[encoded]; return 0; }
    if (encoded == 0x1001) { *speed = B57600; return 0; }
    if (encoded == 0x1002) { *speed = B115200; return 0; }
    return -1;
}

static void termios_to_linux(const struct termios *host,
    struct linux_termios *guest)
{
    unsigned i;
    memset(guest, 0, sizeof(*guest));
    guest->input = (uint32_t)host->c_iflag & 0x3fffu;
    guest->output = (uint32_t)host->c_oflag & 0xffffu;
    guest->control = ((uint32_t)host->c_cflag & 0xff0u) |
        speed_to_linux(cfgetospeed(host));
    guest->local = (uint32_t)host->c_lflag & 0x8fffu;
    for (i = 0; i != ARRAY_COUNT(linux_cc); ++i)
        guest->characters[i] = i != 5 && i != 6 &&
            host->c_cc[linux_cc[i]] == QNX_DISABLED_CHARACTER ? 0 :
            host->c_cc[linux_cc[i]];
}

static int termios_from_linux(const struct linux_termios *guest,
    struct termios *host)
{
    speed_t speed;
    unsigned i;
    if (linux_to_speed(guest->control, &speed) != 0) return -EINVAL;
    host->c_iflag = guest->input & 0x3fffu;
    host->c_oflag = guest->output & 0xffffu;
    host->c_cflag = guest->control & 0xff0u;
    host->c_lflag = guest->local & 0x8fffu;
    for (i = 0; i != ARRAY_COUNT(linux_cc); ++i)
        host->c_cc[linux_cc[i]] = i != 5 && i != 6 &&
            guest->characters[i] == 0 ? QNX_DISABLED_CHARACTER :
            guest->characters[i];
    if (cfsetispeed(host, speed) != 0 || cfsetospeed(host, speed) != 0)
        return -(int32_t)linux_errno_number(errno);
    return 0;
}

static int32_t termios_get(int fd, void *argument)
{
    struct termios host;
    struct linux_termios guest;
    if (argument == 0) return -EFAULT;
    if (tcgetattr(fd, &host) != 0)
        return -(int32_t)linux_errno_number(errno);
    termios_to_linux(&host, &guest);
    memcpy(argument, &guest, sizeof(guest));
    return 0;
}

static int32_t termios_set(int fd, uint32_t request, const void *argument)
{
    struct termios host;
    struct linux_termios guest;
    int action = request == LINUX_TCSETS ? TCSANOW :
        request == LINUX_TCSETSW ? TCSADRAIN : TCSAFLUSH;
    int result;
    if (argument == 0) return -EFAULT;
    if (tcgetattr(fd, &host) != 0)
        return -(int32_t)linux_errno_number(errno);
    memcpy(&guest, argument, sizeof(guest));
    result = termios_from_linux(&guest, &host);
    if (result != 0) return result;
    return tcsetattr(fd, action, &host) == 0 ? 0 :
        -(int32_t)linux_errno_number(errno);
}

/* The guest int at address is mapped: the loader's and the guest's own
   mappings are known; anything else is probed (msync fails on an unmapped
   page). */
static int guest_int_mapped(const void *address)
{
    uintptr_t start = (uintptr_t)address;
    uintptr_t first = start & ~(uintptr_t)(GUEST_PAGE - 1);
    uintptr_t last = (start + sizeof(int) - 1) & ~(uintptr_t)(GUEST_PAGE - 1);
    if (address == 0 || start > UINTPTR_MAX - sizeof(int)) return 0;
    if (guest_memory_range_owned(start, sizeof(int))) return 1;
    return first != 0 &&
        msync((void *)first, last - first + GUEST_PAGE, MS_ASYNC) == 0;
}

/* FIOASYNC: only AF_UNIX sockets (linux_socket_async_capable); anything
   else would never send SIGIO, or (AF_INET) would leak SIGIO to other
   processes, so it is refused. */
static int32_t async_io_set(int fd, void *guest_argument)
{
    int value;
    if (guest_fd_is_hidden(fd)) return -EBADF;
    if (!guest_int_mapped(guest_argument)) return -EFAULT;
    memcpy(&value, guest_argument, sizeof(value));
    if (!linux_socket_async_capable(fd)) {
        uint32_t arguments[6] = { 0, 0, 0, 0, 0, 0 };
        if (fcntl(fd, F_GETFL) < 0)
            return -(int32_t)linux_errno_number(errno);
        arguments[0] = (uint32_t)fd;
        arguments[1] = LINUX_FIOASYNC;
        arguments[2] = (uint32_t)(uintptr_t)guest_argument;
        return linux_report_unsupported(54, EINVAL,
            "async I/O (FIOASYNC) is only supported on AF_UNIX sockets", arguments);
    }
    value = value != 0;
    return ioctl(fd, FIOASYNC, &value) == 0 ? 0 :
        -(int32_t)linux_errno_number(errno);
}

int32_t linux_ioctl(int fd, uint32_t request, void *guest_argument)
{
    int value;
    struct winsize window;
    switch (request) {
    case LINUX_TFD_IOC_SET_TICKS:
        return linux_timerfd_set_ticks(fd, guest_argument);
    case LINUX_TCGETS: return termios_get(fd, guest_argument);
    case LINUX_TCSETS:
    case LINUX_TCSETSW:
    case LINUX_TCSETSF: return termios_set(fd, request, guest_argument);
    case LINUX_TIOCSCTTY:
        if (tcsetsid(fd, getpid()) == 0) return 0;
        /* Already this session's terminal (QNX gives a session leader
           the tty it opens, and then refuses): Linux answers 0 to the
           session leader only (another member stays EPERM). */
        if (errno != EPERM) return -(int32_t)linux_errno_number(errno);
        if (getsid(0) == getpid() && tcgetsid(fd) == getpid()) return 0;
        return -(int32_t)linux_errno_number(EPERM);
    case LINUX_TIOCGWINSZ:
        if (guest_argument == 0) return -EFAULT;
        if (ioctl(fd, TIOCGWINSZ, &window) != 0)
            return -(int32_t)linux_errno_number(errno);
        memcpy(guest_argument, &window, 8);
        return 0;
    case LINUX_TIOCSWINSZ:
        if (guest_argument == 0) return -EFAULT;
        memcpy(&window, guest_argument, 8);
        return ioctl(fd, TIOCSWINSZ, &window) == 0 ? 0 :
            -(int32_t)linux_errno_number(errno);
    case LINUX_FIONREAD:
        if (guest_argument == 0) return -EFAULT;
        if (ioctl(fd, FIONREAD, &value) != 0)
            return -(int32_t)linux_errno_number(errno);
        memcpy(guest_argument, &value, sizeof(value));
        return 0;
    case LINUX_FIONBIO:
        if (guest_argument == 0) return -EFAULT;
        {
            int requested, typed;
            memcpy(&requested, guest_argument, sizeof(requested));
            /* A typed object (eventfd) keeps O_NONBLOCK itself and its
               native fd must stay nonblocking. */
            typed = guest_fd_dispatch_get_status(fd, &value);
            if (typed == 0) value = fcntl(fd, F_GETFL);
            if (value < 0) return -(int32_t)linux_errno_number(errno);
            if (requested) value |= O_NONBLOCK;
            else value &= ~O_NONBLOCK;
            typed = guest_fd_dispatch_set_status(fd, value);
            if (typed != 0)
                return typed > 0 ? 0 : -(int32_t)linux_errno_number(errno);
            return fcntl(fd, F_SETFL, value) == 0 ? 0 :
                -(int32_t)linux_errno_number(errno);
        }
    case LINUX_FIOASYNC: return async_io_set(fd, guest_argument);
    case LINUX_TIOCGPTN:
        if (guest_argument == 0) return -EFAULT;
        {
            const char *name = ttyname(fd);
            char *end;
            long number;
            if (name == 0) return -(int32_t)linux_errno_number(errno);
            if (strncmp(name, "/dev/ptyp", 9) != 0) return -ENOTTY;
            number = strtol(name + 9, &end, 10);
            if (*end != '\0' || number < 0 || number > INT_MAX)
                return -ENOTTY;
            value = (int)number;
            memcpy(guest_argument, &value, sizeof(value));
            return 0;
        }
    case LINUX_TIOCSPTLCK:
        if (guest_argument == 0) return -EFAULT;
        memcpy(&value, guest_argument, sizeof(value));
        if (value != 0) return -LINUX_EOPNOTSUPP;
        if (ttyname(fd) == 0) return -(int32_t)linux_errno_number(errno);
        return 0;
    case LINUX_TIOCGPGRP:
    case LINUX_TIOCGSID:
        /* QNX pids (the group's or session's leader) as guest ids. */
        if (guest_argument == 0) return -EFAULT;
        value = (int)(request == LINUX_TIOCGPGRP ? tcgetpgrp(fd) :
            tcgetsid(fd));
        if (value < 0) return -(int32_t)linux_errno_number(errno);
        if (value > 0) {
            int32_t id = guest_pid_from_qnx((pid_t)value);
            if (id < 0) return id;
            value = (int)id;
        }
        memcpy(guest_argument, &value, sizeof(value));
        return 0;
    case LINUX_TIOCSPGRP:
        if (guest_argument == 0) return -EFAULT;
        memcpy(&value, guest_argument, sizeof(value));
        if (value < 0) return -EINVAL;
        {
            pid_t group = guest_pid_to_qnx((int32_t)value);
            if (group < 0) return -ESRCH;
            return tcsetpgrp(fd, group) == 0 ? 0 :
                -(int32_t)linux_errno_number(errno);
        }
    default:
        if (linux_netif_ioctl_owns(request))
            return linux_netif_ioctl(fd, request, guest_argument);
        return -ENOTTY;
    }
}
