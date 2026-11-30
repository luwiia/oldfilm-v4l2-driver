// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/videodev2.h>
#include <media/v4l2-device.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-fh.h>
#include <media/v4l2-event.h>
#include <media/videobuf2-v4l2.h>
#include <media/videobuf2-vmalloc.h>

#define DRV_NAME "oldfilm_cam"
#define WIDTH  640
#define HEIGHT 480
#define BYTES_PER_PIXEL 3
#define OLDFILM_FRAME_SIZE (WIDTH * HEIGHT * BYTES_PER_PIXEL)
#define FPS 30
#define FRAME_PERIOD_NS (1000000000ULL / FPS)
#define MAX_SCRATCHES 20

#define V4L2_CID_OLDFILM_GRAIN     (V4L2_CID_USER_BASE + 0x1001)
#define V4L2_CID_OLDFILM_SCRATCHES (V4L2_CID_USER_BASE + 0x1002)

struct scratch {
    int x;
    int ttl;
    int alpha;
};

struct oldfilm_buffer {
    struct vb2_v4l2_buffer vb;
    struct list_head list;
};

struct oldfilm_dev {
    struct v4l2_device v4l2_dev;
    struct video_device vdev;
    struct vb2_queue queue;
    struct v4l2_ctrl_handler ctrl_handler;

    struct mutex lock;
    spinlock_t slock;
    struct list_head buf_list;
    struct hrtimer timer;

    u32 sequence;
    u32 rng_state;

    s32 grain_level;
    s32 scratch_count;

    struct scratch scratches[MAX_SCRATCHES];
};

static struct oldfilm_dev *g_dev;

static inline u32 xorshift32(u32 *state)
{
    u32 x = *state;
    if (x == 0)
        x = 0x12345678;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static inline u8 clamp_u8(int val)
{
    if (val < 0)
        return 0;
    if (val > 255)
        return 255;
    return (u8)val;
}

static void generate_oldfilm_frame(struct oldfilm_dev *dev, u8 *dst)
{
    int x, y, i;
    int bar_width = WIDTH / 8;
    int bar_pos = (dev->sequence * 4) % WIDTH;
    s32 grain = READ_ONCE(dev->grain_level);
    s32 active_scratches = READ_ONCE(dev->scratch_count);
    u32 rng = dev->rng_state;

    static const u8 bars[8][3] = {
        {235, 235, 235},
        {235, 235, 16},
        {16,  235, 235},
        {16,  235, 16},
        {235, 16,  235},
        {235, 16,  16},
        {16,  16,  235},
        {32,  32,  32}
    };

    for (i = 0; i < MAX_SCRATCHES; i++) {
        if (i >= active_scratches) {
            dev->scratches[i].ttl = 0;
            continue;
        }
        if (dev->scratches[i].ttl <= 0) {
            if ((xorshift32(&rng) & 3) == 0) {
                dev->scratches[i].x = xorshift32(&rng) % WIDTH;
                dev->scratches[i].ttl = 4 + (xorshift32(&rng) & 15);
                dev->scratches[i].alpha = 90 + (xorshift32(&rng) & 127);
            }
        } else {
            dev->scratches[i].ttl--;
            dev->scratches[i].x += (int)(xorshift32(&rng) % 3) - 1;
            if (dev->scratches[i].x < 0)
                dev->scratches[i].x = 0;
            if (dev->scratches[i].x >= WIDTH)
                dev->scratches[i].x = WIDTH - 1;
        }
    }

    for (y = 0; y < HEIGHT; y++) {
        u8 *row = dst + y * WIDTH * BYTES_PER_PIXEL;

        for (x = 0; x < WIDTH; x++) {
            int idx = x / bar_width;
            int r, g, b;

            if (idx > 7)
                idx = 7;

            r = bars[idx][0];
            g = bars[idx][1];
            b = bars[idx][2];

            if (y > HEIGHT - 60 && y < HEIGHT - 20 &&
                x >= bar_pos && x < bar_pos + 40) {
                r = 255;
                g = 255;
                b = 255;
            }

            {
                int luma = (77 * r + 150 * g + 29 * b) >> 8;
                r = luma + 18;
                g = luma + 6;
                b = luma - 12;
            }

            if (grain > 0) {
                int rnd_signed = (int)(xorshift32(&rng) & 0xFF) - 128;
                int noise = (rnd_signed * grain) >> 7;
                r += noise;
                g += noise;
                b += noise;
            }

            row[x * 3 + 0] = clamp_u8(r);
            row[x * 3 + 1] = clamp_u8(g);
            row[x * 3 + 2] = clamp_u8(b);
        }

        for (i = 0; i < active_scratches; i++) {
            if (dev->scratches[i].ttl > 0) {
                int sx = dev->scratches[i].x;
                int alpha = dev->scratches[i].alpha;
                u8 *px = row + sx * 3;

                px[0] = clamp_u8(px[0] + alpha);
                px[1] = clamp_u8(px[1] + alpha);
                px[2] = clamp_u8(px[2] + alpha);
            }
        }
    }

    dev->rng_state = rng;
}

static enum hrtimer_restart oldfilm_timer_cb(struct hrtimer *timer)
{
    struct oldfilm_dev *dev = container_of(timer, struct oldfilm_dev, timer);
    struct oldfilm_buffer *buf = NULL;
    unsigned long flags;

    spin_lock_irqsave(&dev->slock, flags);
    if (!list_empty(&dev->buf_list)) {
        buf = list_first_entry(&dev->buf_list, struct oldfilm_buffer, list);
        list_del(&buf->list);
    }
    spin_unlock_irqrestore(&dev->slock, flags);

    if (buf) {
        void *vbuf = vb2_plane_vaddr(&buf->vb.vb2_buf, 0);
        if (vbuf) {
            generate_oldfilm_frame(dev, vbuf);
            vb2_set_plane_payload(&buf->vb.vb2_buf, 0, OLDFILM_FRAME_SIZE);
        }
        buf->vb.vb2_buf.timestamp = ktime_get_ns();
        buf->vb.sequence = dev->sequence++;
        buf->vb.field = V4L2_FIELD_NONE;
        vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_DONE);
    }

    hrtimer_forward_now(timer, ns_to_ktime(FRAME_PERIOD_NS));
    return HRTIMER_RESTART;
}

static int queue_setup(struct vb2_queue *vq, unsigned int *nbuffers,
               unsigned int *nplanes, unsigned int sizes[],
               struct device *alloc_devs[])
{
    if (*nbuffers < 2)
        *nbuffers = 2;
    *nplanes = 1;
    sizes[0] = OLDFILM_FRAME_SIZE;
    return 0;
}

static void buf_queue(struct vb2_buffer *vb)
{
    struct oldfilm_dev *dev = vb2_get_drv_priv(vb->vb2_queue);
    struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
    struct oldfilm_buffer *buf = container_of(vbuf, struct oldfilm_buffer, vb);
    unsigned long flags;

    spin_lock_irqsave(&dev->slock, flags);
    list_add_tail(&buf->list, &dev->buf_list);
    spin_unlock_irqrestore(&dev->slock, flags);
}

static int start_streaming(struct vb2_queue *vq, unsigned int count)
{
    struct oldfilm_dev *dev = vb2_get_drv_priv(vq);
    dev->sequence = 0;
    hrtimer_start(&dev->timer, ns_to_ktime(FRAME_PERIOD_NS), HRTIMER_MODE_REL);
    return 0;
}

static void stop_streaming(struct vb2_queue *vq)
{
    struct oldfilm_dev *dev = vb2_get_drv_priv(vq);
    struct oldfilm_buffer *buf, *tmp;
    unsigned long flags;

    hrtimer_cancel(&dev->timer);

    spin_lock_irqsave(&dev->slock, flags);
    list_for_each_entry_safe(buf, tmp, &dev->buf_list, list) {
        list_del(&buf->list);
        vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_ERROR);
    }
    spin_unlock_irqrestore(&dev->slock, flags);
}

static const struct vb2_ops oldfilm_vb2_ops = {
    .queue_setup     = queue_setup,
    .buf_queue       = buf_queue,
    .start_streaming = start_streaming,
    .stop_streaming  = stop_streaming,
    .wait_prepare    = vb2_ops_wait_prepare,
    .wait_finish     = vb2_ops_wait_finish,
};

static int oldfilm_s_ctrl(struct v4l2_ctrl *ctrl)
{
    struct oldfilm_dev *dev = container_of(ctrl->handler,
                        struct oldfilm_dev, ctrl_handler);

    switch (ctrl->id) {
    case V4L2_CID_OLDFILM_GRAIN:
        WRITE_ONCE(dev->grain_level, ctrl->val);
        break;
    case V4L2_CID_OLDFILM_SCRATCHES:
        WRITE_ONCE(dev->scratch_count, ctrl->val);
        break;
    default:
        return -EINVAL;
    }
    return 0;
}

static const struct v4l2_ctrl_ops oldfilm_ctrl_ops = {
    .s_ctrl = oldfilm_s_ctrl,
};

static const struct v4l2_ctrl_config ctrl_grain_cfg = {
    .ops   = &oldfilm_ctrl_ops,
    .id    = V4L2_CID_OLDFILM_GRAIN,
    .name  = "Film Grain Intensity",
    .type  = V4L2_CTRL_TYPE_INTEGER,
    .min   = 0,
    .max   = 100,
    .step  = 1,
    .def   = 35,
};

static const struct v4l2_ctrl_config ctrl_scratches_cfg = {
    .ops   = &oldfilm_ctrl_ops,
    .id    = V4L2_CID_OLDFILM_SCRATCHES,
    .name  = "Film Scratches Count",
    .type  = V4L2_CTRL_TYPE_INTEGER,
    .min   = 0,
    .max   = MAX_SCRATCHES,
    .step  = 1,
    .def   = 5,
};

static int vidioc_querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
    strscpy(cap->driver, DRV_NAME, sizeof(cap->driver));
    strscpy(cap->card, "Old Film Virtual Camera", sizeof(cap->card));
    strscpy(cap->bus_info, "platform:oldfilm_cam", sizeof(cap->bus_info));
    return 0;
}

static int vidioc_enum_fmt_vid_cap(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
    if (f->index > 0)
        return -EINVAL;
    f->pixelformat = V4L2_PIX_FMT_RGB24;
    return 0;
}

static int vidioc_g_fmt_vid_cap(struct file *file, void *priv, struct v4l2_format *f)
{
    f->fmt.pix.width        = WIDTH;
    f->fmt.pix.height       = HEIGHT;
    f->fmt.pix.pixelformat  = V4L2_PIX_FMT_RGB24;
    f->fmt.pix.field        = V4L2_FIELD_NONE;
    f->fmt.pix.bytesperline = WIDTH * BYTES_PER_PIXEL;
    f->fmt.pix.sizeimage    = OLDFILM_FRAME_SIZE;
    f->fmt.pix.colorspace   = V4L2_COLORSPACE_SRGB;
    return 0;
}

static int vidioc_try_fmt_vid_cap(struct file *file, void *priv, struct v4l2_format *f)
{
    return vidioc_g_fmt_vid_cap(file, priv, f);
}

static int vidioc_s_fmt_vid_cap(struct file *file, void *priv, struct v4l2_format *f)
{
    if (vb2_is_busy(&g_dev->queue))
        return -EBUSY;
    return vidioc_g_fmt_vid_cap(file, priv, f);
}

static int vidioc_enum_input(struct file *file, void *priv, struct v4l2_input *inp)
{
    if (inp->index > 0)
        return -EINVAL;
    inp->type = V4L2_INPUT_TYPE_CAMERA;
    strscpy(inp->name, "Virtual Old Film Sensor", sizeof(inp->name));
    return 0;
}

static int vidioc_g_input(struct file *file, void *priv, unsigned int *i)
{
    *i = 0;
    return 0;
}

static int vidioc_s_input(struct file *file, void *priv, unsigned int i)
{
    return (i == 0) ? 0 : -EINVAL;
}

static int vidioc_g_parm(struct file *file, void *priv, struct v4l2_streamparm *parm)
{
    if (parm->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
        return -EINVAL;
    parm->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
    parm->parm.capture.timeperframe.numerator = 1;
    parm->parm.capture.timeperframe.denominator = FPS;
    parm->parm.capture.readbuffers = 2;
    return 0;
}

static int vidioc_s_parm(struct file *file, void *priv, struct v4l2_streamparm *parm)
{
    return vidioc_g_parm(file, priv, parm);
}

static const struct v4l2_ioctl_ops oldfilm_ioctl_ops = {
    .vidioc_querycap          = vidioc_querycap,
    .vidioc_enum_fmt_vid_cap  = vidioc_enum_fmt_vid_cap,
    .vidioc_g_fmt_vid_cap     = vidioc_g_fmt_vid_cap,
    .vidioc_try_fmt_vid_cap   = vidioc_try_fmt_vid_cap,
    .vidioc_s_fmt_vid_cap     = vidioc_s_fmt_vid_cap,
    .vidioc_enum_input        = vidioc_enum_input,
    .vidioc_g_input           = vidioc_g_input,
    .vidioc_s_input           = vidioc_s_input,
    .vidioc_g_parm            = vidioc_g_parm,
    .vidioc_s_parm            = vidioc_s_parm,
    .vidioc_reqbufs           = vb2_ioctl_reqbufs,
    .vidioc_querybuf          = vb2_ioctl_querybuf,
    .vidioc_qbuf              = vb2_ioctl_qbuf,
    .vidioc_dqbuf             = vb2_ioctl_dqbuf,
    .vidioc_streamon          = vb2_ioctl_streamon,
    .vidioc_streamoff         = vb2_ioctl_streamoff,
    .vidioc_log_status        = v4l2_ctrl_log_status,
    .vidioc_subscribe_event   = v4l2_ctrl_subscribe_event,
    .vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static const struct v4l2_file_operations oldfilm_fops = {
    .owner          = THIS_MODULE,
    .open           = v4l2_fh_open,
    .release        = vb2_fop_release,
    .read           = vb2_fop_read,
    .poll           = vb2_fop_poll,
    .unlocked_ioctl = video_ioctl2,
    .mmap           = vb2_fop_mmap,
};

static int __init oldfilm_init(void)
{
    int ret;
    struct vb2_queue *q;

    g_dev = kzalloc(sizeof(*g_dev), GFP_KERNEL);
    if (!g_dev)
        return -ENOMEM;

    mutex_init(&g_dev->lock);
    spin_lock_init(&g_dev->slock);
    INIT_LIST_HEAD(&g_dev->buf_list);
    hrtimer_init(&g_dev->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    g_dev->timer.function = oldfilm_timer_cb;

    g_dev->rng_state = 0x9E3779B9;
    g_dev->grain_level = 35;
    g_dev->scratch_count = 5;

    strscpy(g_dev->v4l2_dev.name, DRV_NAME, sizeof(g_dev->v4l2_dev.name));
    ret = v4l2_device_register(NULL, &g_dev->v4l2_dev);
    if (ret)
        goto err_free;

    v4l2_ctrl_handler_init(&g_dev->ctrl_handler, 2);
    v4l2_ctrl_new_custom(&g_dev->ctrl_handler, &ctrl_grain_cfg, NULL);
    v4l2_ctrl_new_custom(&g_dev->ctrl_handler, &ctrl_scratches_cfg, NULL);
    if (g_dev->ctrl_handler.error) {
        ret = g_dev->ctrl_handler.error;
        goto err_v4l2;
    }
    g_dev->v4l2_dev.ctrl_handler = &g_dev->ctrl_handler;

    q = &g_dev->queue;
    q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    q->io_modes = VB2_MMAP | VB2_READ;
    q->drv_priv = g_dev;
    q->buf_struct_size = sizeof(struct oldfilm_buffer);
    q->ops = &oldfilm_vb2_ops;
    q->mem_ops = &vb2_vmalloc_memops;
    q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
    q->lock = &g_dev->lock;

    ret = vb2_queue_init(q);
    if (ret)
        goto err_ctrl;

    strscpy(g_dev->vdev.name, "Old Film Camera", sizeof(g_dev->vdev.name));
    g_dev->vdev.v4l2_dev  = &g_dev->v4l2_dev;
    g_dev->vdev.fops      = &oldfilm_fops;
    g_dev->vdev.ioctl_ops = &oldfilm_ioctl_ops;
    g_dev->vdev.release   = video_device_release_empty;
    g_dev->vdev.lock      = &g_dev->lock;
    g_dev->vdev.queue     = q;
    g_dev->vdev.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_READWRITE;
    video_set_drvdata(&g_dev->vdev, g_dev);

    ret = video_register_device(&g_dev->vdev, VFL_TYPE_VIDEO, -1);
    if (ret)
        goto err_ctrl;

    pr_info("%s: registered as /dev/video%d\n", DRV_NAME, g_dev->vdev.num);
    return 0;

err_ctrl:
    v4l2_ctrl_handler_free(&g_dev->ctrl_handler);
err_v4l2:
    v4l2_device_unregister(&g_dev->v4l2_dev);
err_free:
    kfree(g_dev);
    return ret;
}

static void __exit oldfilm_exit(void)
{
    hrtimer_cancel(&g_dev->timer);
    video_unregister_device(&g_dev->vdev);
    v4l2_ctrl_handler_free(&g_dev->ctrl_handler);
    v4l2_device_unregister(&g_dev->v4l2_dev);
    kfree(g_dev);
    pr_info("%s: unloaded\n", DRV_NAME);
}

module_init(oldfilm_init);
module_exit(oldfilm_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Blinova K.S.");
MODULE_DESCRIPTION("Virtual V4L2 Camera with Old Film Effect (Grain & Scratches)");
