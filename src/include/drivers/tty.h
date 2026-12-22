#ifndef MYOS_DRIVERS_TTY_H
#define MYOS_DRIVERS_TTY_H

#include "fs/vfs.h"
#include "mm/vmm.h"
#include "types.h"

/* Linux RISC-V 64 termios ABI (include/uapi/asm-generic/termbits.h) */
#define TTY_NCCS 19

struct linux_termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[TTY_NCCS];
};

struct linux_termios2 {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[TTY_NCCS];
    uint32_t c_ispeed;
    uint32_t c_ospeed;
};

struct linux_winsize {
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;
};

/* c_iflag bits */
#define TTY_INLCR  0x0040U
#define TTY_IGNCR  0x0080U
#define TTY_ICRNL  0x0100U
#define TTY_IXON   0x0400U
#define TTY_IUTF8  0x4000U

/* c_oflag bits */
#define TTY_OPOST  0x0001U
#define TTY_ONLCR  0x0004U
#define TTY_OCRNL  0x0008U
#define TTY_ONOCR  0x0010U
#define TTY_ONLRET 0x0020U

/* c_cflag bits */
#define TTY_B38400 0x000FU
#define TTY_CS8    0x0030U
#define TTY_CREAD  0x0080U
#define TTY_CLOCAL 0x0800U

/* c_lflag bits */
#define TTY_ISIG    0x0001U
#define TTY_ICANON  0x0002U
#define TTY_ECHO    0x0008U
#define TTY_ECHOE   0x0010U
#define TTY_ECHOK   0x0020U
#define TTY_ECHONL  0x0040U
#define TTY_NOFLSH  0x0080U
#define TTY_ECHOCTL 0x0200U
#define TTY_IEXTEN  0x8000U

/* c_cc indices */
#define TTY_VINTR   0
#define TTY_VQUIT   1
#define TTY_VERASE  2
#define TTY_VKILL   3
#define TTY_VEOF    4
#define TTY_VTIME   5
#define TTY_VMIN    6
#define TTY_VSTART  8
#define TTY_VSTOP   9
#define TTY_VSUSP   10
#define TTY_VEOL    11
#define TTY_VWERASE 14
#define TTY_VLNEXT  15

/* Linux ioctl numbers (include/uapi/asm-generic/ioctls.h) */
#define TCGETS     0x5401UL
#define TCSETS     0x5402UL
#define TCSETSW    0x5403UL
#define TCSETSF    0x5404UL
#define TCFLSH     0x540BUL
#define TIOCSCTTY  0x540EUL
#define TIOCGPGRP  0x540FUL
#define TIOCSPGRP  0x5410UL
#define TIOCOUTQ   0x5411UL
#define TIOCGWINSZ 0x5413UL
#define TIOCSWINSZ 0x5414UL
#define FIONREAD   0x541BUL
#define TIOCGSID   0x5429UL
#define TCGETS2    0x802C542AUL
#define TCSETS2    0x402C542BUL
#define TCSETSW2   0x402C542CUL
#define TCSETSF2   0x402C542DUL

#define TCIFLUSH   0
#define TCOFLUSH   1
#define TCIOFLUSH  2

void tty_init(void);
void tty_attach(int fg_pgrp);
void tty_detach(void);
bool tty_is_attached(void);
void tty_rx_bytes(const uint8_t *buf, size_t len);
int tty_kconsole_getc(void);
int tty_ioctl(uint64_t req, uintptr_t argp, pagetable_t user_pt, int cur_pgid);
const struct vnode_ops *tty_vfs_ops(void);

#endif /* MYOS_DRIVERS_TTY_H */
