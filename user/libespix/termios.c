/* termios over a terminal's ioctls, which the kernel answers from the session's tty (fds 0-2). */
#include <errno.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

int tcgetattr(int fd, struct termios *p)
{
    return ioctl(fd, TCGETS, p);
}

int tcsetattr(int fd, int act, const struct termios *p)
{
    if (act < TCSANOW || act > TCSAFLUSH) {
        errno = EINVAL;
        return -1;
    }
    return ioctl(fd, TCSETS + act, (void *)p);
}

int tcflush(int fd, int sel)
{
    return ioctl(fd, TCFLSH, (void *)(long)sel);
}

int tcdrain(int fd)
{
    return ioctl(fd, TCSBRK, (void *)1);
}

int tcflow(int fd, int action)
{
    return ioctl(fd, TCXONC, (void *)(long)action);
}

int tcsendbreak(int fd, int duration)
{
    (void)duration;
    return ioctl(fd, TCSBRK, (void *)0);
}

pid_t tcgetpgrp(int fd)
{
    int pg;
    return (ioctl(fd, TIOCGPGRP, &pg) == 0) ? (pid_t)pg : -1;
}

int tcsetpgrp(int fd, pid_t pgrp)
{
    int pg = (int)pgrp;
    return ioctl(fd, TIOCSPGRP, &pg);
}

void cfmakeraw(struct termios *p)
{
    p->c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    p->c_oflag &= ~(tcflag_t)OPOST;
    p->c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    p->c_cflag &= ~(tcflag_t)(CSIZE | PARENB);
    p->c_cflag |= CS8;
    p->c_cc[VMIN]  = 1;
    p->c_cc[VTIME] = 0;
}

/* One speed, in c_cflag, for both ways. */
speed_t cfgetospeed(const struct termios *p) { return p->c_cflag & CBAUD; }
speed_t cfgetispeed(const struct termios *p) { return cfgetospeed(p); }

int cfsetospeed(struct termios *p, speed_t sp)
{
    if (sp & ~(speed_t)CBAUD) {
        errno = EINVAL;
        return -1;
    }
    p->c_cflag = (p->c_cflag & ~(tcflag_t)CBAUD) | sp;
    return 0;
}

int cfsetispeed(struct termios *p, speed_t sp)
{
    return (sp != 0) ? cfsetospeed(p, sp) : 0;
}
