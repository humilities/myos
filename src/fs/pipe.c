#include "fs/pipe.h"
#include "lib/spinlock.h"
#include "mm/kmalloc.h"
#include "proc/task.h"
#include "string.h"

#define PIPE_BUF_SIZE 1024U
#define PIPE_EINTR    (-4)
#define PIPE_EPIPE    (-32)

struct pipe {
    struct spinlock lock;
    uint8_t buf[PIPE_BUF_SIZE];
    size_t rpos;
    size_t wpos;
    size_t count;
    int readers;
    int writers;
    int read_chan;
    int write_chan;
    struct vnode r_vn;
    struct vnode w_vn;
};

static ssize_t pipe_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    UNUSED(offset);
    struct pipe *p = (struct pipe *)vn->priv;
    if (count == 0) {
        return 0;
    }

    spin_lock(&p->lock);
    while (p->count == 0 && p->writers > 0) {
        if (task_has_pending_signal(task_current())) {
            spin_unlock(&p->lock);
            return PIPE_EINTR;
        }
        task_sleep(&p->read_chan, &p->lock);
    }
    if (p->count == 0) {
        /* EOF: buffer empty and no writers remain */
        spin_unlock(&p->lock);
        return 0;
    }

    uint8_t *dst = (uint8_t *)buf;
    size_t n = 0;
    while (n < count && p->count > 0) {
        dst[n++] = p->buf[p->rpos];
        p->rpos = (p->rpos + 1U) % PIPE_BUF_SIZE;
        p->count--;
    }
    spin_unlock(&p->lock);

    task_wakeup(&p->write_chan);
    poll_notify();
    return (ssize_t)n;
}

static ssize_t pipe_write(struct vnode *vn, size_t offset, const void *buf, size_t count) {
    UNUSED(offset);
    struct pipe *p = (struct pipe *)vn->priv;
    if (count == 0) {
        return 0;
    }

    const uint8_t *src = (const uint8_t *)buf;
    size_t n = 0;

    spin_lock(&p->lock);
    while (n < count) {
        if (p->readers == 0) {
            spin_unlock(&p->lock);
            return (n > 0) ? (ssize_t)n : PIPE_EPIPE;
        }
        while (p->count == PIPE_BUF_SIZE && p->readers > 0) {
            if (task_has_pending_signal(task_current())) {
                spin_unlock(&p->lock);
                return (n > 0) ? (ssize_t)n : PIPE_EINTR;
            }
            task_sleep(&p->write_chan, &p->lock);
        }
        if (p->readers == 0) {
            spin_unlock(&p->lock);
            return (n > 0) ? (ssize_t)n : PIPE_EPIPE;
        }

        while (n < count && p->count < PIPE_BUF_SIZE) {
            p->buf[p->wpos] = src[n++];
            p->wpos = (p->wpos + 1U) % PIPE_BUF_SIZE;
            p->count++;
        }
        spin_unlock(&p->lock);
        task_wakeup(&p->read_chan);
        poll_notify();
        if (n < count) {
            spin_lock(&p->lock);
        } else {
            return (ssize_t)n;
        }
    }
    spin_unlock(&p->lock);
    return (ssize_t)n;
}

static void pipe_close_read(struct file *f) {
    struct pipe *p = (struct pipe *)f->vnode->priv;
    bool free_pipe = false;
    spin_lock(&p->lock);
    p->readers--;
    if (p->readers == 0 && p->writers == 0) {
        free_pipe = true;
    }
    spin_unlock(&p->lock);

    task_wakeup(&p->write_chan);
    poll_notify();
    if (free_pipe) {
        kfree(p);
    }
}

static void pipe_close_write(struct file *f) {
    struct pipe *p = (struct pipe *)f->vnode->priv;
    bool free_pipe = false;
    spin_lock(&p->lock);
    p->writers--;
    if (p->readers == 0 && p->writers == 0) {
        free_pipe = true;
    }
    spin_unlock(&p->lock);

    task_wakeup(&p->read_chan);
    poll_notify();
    if (free_pipe) {
        kfree(p);
    }
}

static short pipe_poll_read(struct vnode *vn, short events) {
    struct pipe *p = (struct pipe *)vn->priv;
    short revents = 0;
    spin_lock(&p->lock);
    if (p->count > 0 && (events & POLLIN)) {
        revents |= POLLIN;
    }
    if (p->writers == 0) {
        revents |= POLLHUP;
        if (events & POLLIN) {
            revents |= POLLIN;
        }
    }
    spin_unlock(&p->lock);
    return revents;
}

static short pipe_poll_write(struct vnode *vn, short events) {
    struct pipe *p = (struct pipe *)vn->priv;
    short revents = 0;
    spin_lock(&p->lock);
    if (p->readers == 0) {
        revents |= POLLERR;
    } else if (p->count < PIPE_BUF_SIZE && (events & POLLOUT)) {
        revents |= POLLOUT;
    }
    spin_unlock(&p->lock);
    return revents;
}

static const struct vnode_ops g_pipe_r_ops = {
    .read = pipe_read,
    .write = NULL,
    .poll = pipe_poll_read,
    .close = pipe_close_read,
};

static const struct vnode_ops g_pipe_w_ops = {
    .read = NULL,
    .write = pipe_write,
    .poll = pipe_poll_write,
    .close = pipe_close_write,
};

int pipe_create(struct file **out_r, struct file **out_w) {
    if (!out_r || !out_w) {
        return -1;
    }

    struct pipe *p = (struct pipe *)kmalloc(sizeof(struct pipe));
    if (!p) {
        return -1;
    }
    memset(p, 0, sizeof(*p));
    spin_init(&p->lock, "pipe");
    p->readers = 1;
    p->writers = 1;

    p->r_vn.type = VNODE_PIPE;
    p->r_vn.ops = &g_pipe_r_ops;
    p->r_vn.priv = p;

    p->w_vn.type = VNODE_PIPE;
    p->w_vn.ops = &g_pipe_w_ops;
    p->w_vn.priv = p;

    struct file *fr = (struct file *)kmalloc(sizeof(struct file));
    struct file *fw = (struct file *)kmalloc(sizeof(struct file));
    if (!fr || !fw) {
        if (fr) kfree(fr);
        if (fw) kfree(fw);
        kfree(p);
        return -1;
    }

    fr->vnode = &p->r_vn;
    fr->offset = 0;
    fr->flags = O_RDONLY;
    fr->refcount = 1;

    fw->vnode = &p->w_vn;
    fw->offset = 0;
    fw->flags = O_WRONLY;
    fw->refcount = 1;

    *out_r = fr;
    *out_w = fw;
    return 0;
}
