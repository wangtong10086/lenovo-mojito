// SPDX-License-Identifier: GPL-2.0-only
/* Aggregate VIDC input-queue occupancy for the TB522FU. No frame data,
 * addresses or per-client statistics leave the kernel. */
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/tracepoint.h>
#include <media/videobuf2-core.h>
#include <linux/videodev2.h>

struct engine {
	int minor;
	unsigned int depth;
	u64 start, busy;
};

static struct engine engines[2] = { { .minor = -1 }, { .minor = -1 } };
static DEFINE_SPINLOCK(counter_lock);

/* VB2 knows the buffer but not the minor. The matching V4L2 QBUF success
 * runs on the same task and knows the minor. Join only nonempty inputs,
 * never the empty CAPTURE buffers which stay posted even during idle.
 * Pointers are identity tokens only and never dereferenced after a probe. */
struct input {
	const struct vb2_buffer *buffer;
	const struct task_struct *submitter;
	unsigned int index;
	struct engine *engine;
	bool queued;
};

static struct input inputs[256];

static void finish(struct input *in)
{
	struct engine *e = in->engine;

	if (e && in->queued && !--e->depth)
		e->busy += ktime_get_ns() - e->start;
	*in = (struct input){};
}

static void begin(struct engine *e)
{
	if (!e->depth++)
		e->start = ktime_get_ns();
}

/* Discard canceled pre-STREAMON submissions when reusing the buffer.
 * If full, recycle only a pending slot, never a running job. */
static void submitted(void *data, struct vb2_queue *q, struct vb2_buffer *vb)
{
	struct input *slot = NULL, *pending = NULL;
	unsigned long flags;
	int i;

	if (vb->type != V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
		return;
	spin_lock_irqsave(&counter_lock, flags);
	for (i = 0; i < ARRAY_SIZE(inputs); i++) {
		struct input *in = &inputs[i];

		if (in->buffer == vb || in->submitter == current) {
			finish(in);
			slot = in;
		} else if (!slot && !in->buffer) {
			slot = in;
		} else if (!pending && !in->queued && in->engine) {
			pending = in;
		}
	}
	if (!slot)
		slot = pending;
	if (slot && vb->planes[0].bytesused)
		*slot = (struct input){ .buffer = vb, .submitter = current, .index = vb->index };
	spin_unlock_irqrestore(&counter_lock, flags);
}

static void accepted(void *data, int minor, struct v4l2_buffer *buf)
{
	struct engine *e;
	unsigned long flags;
	int i;

	if (buf->type != V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
		return;
	spin_lock_irqsave(&counter_lock, flags);
	e = engines[0].minor == minor ? &engines[0] :
	    engines[1].minor == minor ? &engines[1] : NULL;
	for (i = 0; i < ARRAY_SIZE(inputs); i++) {
		struct input *in = &inputs[i];

		if (in->submitter != current)
			continue;
		if (e && in->index == buf->index) {
			in->submitter = NULL;
			in->engine = e;
			if (in->queued)
				begin(e);
		} else {
			finish(in);
		}
		break;
	}
	spin_unlock_irqrestore(&counter_lock, flags);
}

/* STREAMON may hand buffers to the driver before or after QBUF returns.
 * Count the union of active intervals across all sessions in a direction. */
static void ownership(void *done, struct vb2_queue *q, struct vb2_buffer *vb)
{
	unsigned long flags;
	int i;

	if (vb->type != V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
		return;
	spin_lock_irqsave(&counter_lock, flags);
	for (i = 0; i < ARRAY_SIZE(inputs); i++) {
		struct input *in = &inputs[i];

		if (in->buffer != vb)
			continue;
		if (done)
			finish(in);
		else if (!in->queued) {
			in->queued = true;
			if (in->engine)
				begin(in->engine);
		}
		break;
	}
	spin_unlock_irqrestore(&counter_lock, flags);
}

static struct {
	const char *name;
	void *func;
	void *data;
	struct tracepoint *tp;
} hooks[] = {
	{ "vb2_buf_done", ownership, (void *)1 },
	{ "vb2_buf_queue", ownership },
	{ "v4l2_qbuf", accepted },
	{ "vb2_qbuf", submitted },
};

static void lookup(struct tracepoint *tp, void *unused)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(hooks); i++)
		if (!strcmp(tp->name, hooks[i].name))
			hooks[i].tp = tp;
}

/* Device node numbers are fixed by Iris, V4L2 minors are dynamic. Resolve
 * them from the actual platform device, including after late probe. */
static int resolve_minors(void)
{
	struct device *core, *decoder, *encoder;
	unsigned long flags;
	int ret = -ENODEV;

	core = bus_find_device_by_name(&platform_bus_type, NULL, "aa00000.qcom,vidc");
	if (!core)
		return ret;
	decoder = device_find_child_by_name(core, "video32");
	encoder = device_find_child_by_name(core, "video33");
	if (decoder && encoder && decoder->devt != encoder->devt) {
		spin_lock_irqsave(&counter_lock, flags);
		engines[0].minor = MINOR(decoder->devt);
		engines[1].minor = MINOR(encoder->devt);
		spin_unlock_irqrestore(&counter_lock, flags);
		ret = 0;
	}
	put_device(encoder);
	put_device(decoder);
	put_device(core);
	return ret;
}

static ssize_t busy_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	unsigned long flags;
	u64 now, busy[2];
	int i;

	if (READ_ONCE(engines[0].minor) < 0 && resolve_minors())
		return -ENODEV;
	spin_lock_irqsave(&counter_lock, flags);
	now = ktime_get_ns();
	for (i = 0; i < ARRAY_SIZE(engines); i++) {
		const struct engine *e = &engines[i];

		busy[i] = e->busy + (e->depth ? now - e->start : 0);
	}
	spin_unlock_irqrestore(&counter_lock, flags);
	return sysfs_emit(buf, "%llu %llu %llu\n", now, busy[0], busy[1]);
}

static struct kobj_attribute busy_attr = __ATTR(mojito_video_busy, 0444, busy_show, NULL);

static void detach(int count)
{
	while (count--) {
		tracepoint_probe_unregister(hooks[count].tp, hooks[count].func,
					    hooks[count].data);
	}
	tracepoint_synchronize_unregister();
}

static int __init video_busy_init(void)
{
	int i, ret;

	for_each_kernel_tracepoint(lookup, NULL);
	for (i = 0; i < ARRAY_SIZE(hooks); i++) {
		if (!hooks[i].tp)
			return -ENODEV;
	}
	resolve_minors();
	for (i = 0; i < ARRAY_SIZE(hooks); i++) {
		ret = tracepoint_probe_register(hooks[i].tp, hooks[i].func, hooks[i].data);
		if (ret)
			goto fail;
	}
	ret = sysfs_create_file(kernel_kobj, &busy_attr.attr);
	if (!ret)
		return 0;
fail:
	detach(i);
	return ret;
}

static void __exit video_busy_exit(void)
{
	sysfs_remove_file(kernel_kobj, &busy_attr.attr);
	detach(ARRAY_SIZE(hooks));
}

module_init(video_busy_init);
module_exit(video_busy_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Mojito VIDC decode and encode input-queue busy time");
