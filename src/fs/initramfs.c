#include "fs/vfs.h"
#include "kprintf.h"
#include "string.h"

extern const uint8_t _initramfs_start[];
extern const uint8_t _initramfs_end[];

struct ustar_header {
    char name[100];
    char mode[8];
    char uid[8];
    char gid[8];
    char size[12];
    char mtime[12];
    char chksum[8];
    char typeflag;
    char linkname[100];
    char magic[6];
    char version[2];
    char uname[32];
    char gname[32];
    char devmajor[8];
    char devminor[8];
    char prefix[155];
    char pad[12];
};

static size_t parse_octal(const char *s, size_t n) {
    size_t val = 0;
    for (size_t i = 0; i < n && s[i] != '\0'; i++) {
        if (s[i] == ' ') {
            continue;
        }
        if (s[i] < '0' || s[i] > '7') {
            break;
        }
        val = (val << 3) | (size_t)(s[i] - '0');
    }
    return val;
}

static bool is_zero_block(const uint8_t *blk) {
    for (size_t i = 0; i < 512; i++) {
        if (blk[i] != 0) {
            return false;
        }
    }
    return true;
}

static ssize_t initramfs_file_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    if (!vn || !vn->priv || offset >= vn->size || count == 0) {
        return 0;
    }
    size_t avail = vn->size - offset;
    if (avail > count) {
        avail = count;
    }
    memcpy(buf, (const uint8_t *)vn->priv + offset, avail);
    return (ssize_t)avail;
}

static const struct vnode_ops g_initramfs_file_ops = {
    .read = initramfs_file_read,
    .write = NULL,
};

static void build_clean_path(const struct ustar_header *hdr, char *out, size_t out_size) {
    char raw[VFS_PATH_MAX];
    size_t pos = 0;

    if (hdr->prefix[0] != '\0') {
        size_t plen = 0;
        while (plen < sizeof(hdr->prefix) && hdr->prefix[plen] != '\0') {
            plen++;
        }
        if (plen > 0 && pos + plen + 1 < sizeof(raw)) {
            memcpy(raw + pos, hdr->prefix, plen);
            pos += plen;
            raw[pos++] = '/';
        }
    }

    size_t nlen = 0;
    while (nlen < sizeof(hdr->name) && hdr->name[nlen] != '\0') {
        nlen++;
    }
    if (nlen > sizeof(raw) - pos - 1) {
        nlen = sizeof(raw) - pos - 1;
    }
    memcpy(raw + pos, hdr->name, nlen);
    pos += nlen;
    raw[pos] = '\0';

    const char *p = raw;
    while (p[0] == '.' && p[1] == '/') {
        p += 2;
    }
    while (*p == '/') {
        p++;
    }

    if (out_size < 2) {
        return;
    }
    out[0] = '/';
    size_t len = strlen(p);
    while (len > 0 && p[len - 1] == '/') {
        len--;
    }
    if (len > out_size - 2) {
        len = out_size - 2;
    }
    memcpy(out + 1, p, len);
    out[1 + len] = '\0';
}

void initramfs_init(void) {
    const uint8_t *cur = _initramfs_start;
    const uint8_t *end = _initramfs_end;
    size_t file_count = 0;
    size_t dir_count = 0;

    while (cur + 512 <= end) {
        if (is_zero_block(cur)) {
            break;
        }
        const struct ustar_header *hdr = (const struct ustar_header *)cur;
        if (memcmp(hdr->magic, "ustar", 5) != 0) {
            kprintf("[initramfs] invalid USTAR header magic\n");
            break;
        }

        size_t size = parse_octal(hdr->size, sizeof(hdr->size));
        const uint8_t *payload = cur + 512;
        size_t padded = (size + 511UL) & ~511UL;
        if (payload + padded > end) {
            kprintf("[initramfs] truncated archive entry\n");
            break;
        }

        char path[VFS_PATH_MAX];
        build_clean_path(hdr, path, sizeof(path));

        if (strcmp(path, "/") != 0) {
            if (hdr->typeflag == '5') {
                vfs_mkdir_p(path);
                dir_count++;
            } else if (hdr->typeflag == '0' || hdr->typeflag == '\0') {
                vfs_add_file(path, VNODE_FILE, &g_initramfs_file_ops,
                             (void *)payload, size);
                file_count++;
            }
        }

        cur = payload + padded;
    }

    kprintf("[init] initramfs mounted: %lu files, %lu dirs (%lu bytes)\n",
            (uint64_t)file_count, (uint64_t)dir_count,
            (uint64_t)(end - _initramfs_start));

    /* Register BusyBox applet aliases in /bin without overriding custom tools */
    struct vnode *bb = vfs_lookup("/bin/busybox");
    if (bb) {
        static const char *const applets[] = {
            "ash", "uname", "awk", "sed", "hexdump", "head", "tail", "sort",
            "uniq", "seq", "expr", "stat", "free", "sleep", "env", "true",
            "false", "vi", "find", "tr", "cut", "md5sum", "sha256sum",
            "mkdir", "rm", "mv", "cp", "dirname", "basename", "pwd", "id",
            "whoami", "yes", "test", "[", "printf", "touch", "tee",
            "less", "more", "stty", "clear", "reset", "resize", "tty", "watch",
            "rmdir", "sync", "ps", "top"
        };
        size_t alias_cnt = 0;
        for (size_t i = 0; i < ARRAY_SIZE(applets); i++) {
            char apath[VFS_PATH_MAX];
            size_t alen = strlen(applets[i]);
            if (5 + alen >= sizeof(apath)) {
                continue;
            }
            memcpy(apath, "/bin/", 5);
            memcpy(apath + 5, applets[i], alen + 1);
            if (!vfs_lookup(apath)) {
                vfs_add_file(apath, VNODE_FILE, bb->ops, bb->priv, bb->size);
                alias_cnt++;
            }
        }
        kprintf("[init] busybox applet aliases registered: %lu\n", (uint64_t)alias_cnt);
    }
}
