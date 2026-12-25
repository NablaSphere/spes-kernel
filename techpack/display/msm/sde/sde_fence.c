// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2020, The Linux Foundation. All rights reserved.
 */

#define pr_fmt(fmt)	"[drm:%s:%d] " fmt, __func__, __LINE__
#include <linux/file.h>
#include <linux/sync_file.h>
#include <linux/dma-fence.h>
#include <linux/uaccess.h>
#include "msm_drv.h"
#include "sde_kms.h"
#include "sde_fence.h"

#define TIMELINE_VAL_LENGTH		128

void *sde_sync_get(uint64_t fd)
{
	/* force signed compare, fdget accepts an int argument */
	return (signed int)fd >= 0 ? sync_file_get_fence(fd) : NULL;
}

void sde_sync_put(void *fence)
{
	if (fence)
		dma_fence_put(fence);
}

signed long sde_sync_wait(void *fnc, long timeout_ms)
{
	struct dma_fence *fence = fnc;
	int rc;
	char timeline_str[TIMELINE_VAL_LENGTH];

	if (!fence)
		return -EINVAL;
	else if (dma_fence_is_signaled(fence))
		return timeout_ms ? msecs_to_jiffies(timeout_ms) : 1;

	rc = dma_fence_wait_timeout(fence, true,
				msecs_to_jiffies(timeout_ms));
	if (!rc || (rc == -EINVAL)) {
		timeline_str[0] = '\0';
		if (fence->ops->timeline_value_str)
			fence->ops->timeline_value_str(fence,
					timeline_str, TIMELINE_VAL_LENGTH);

		SDE_ERROR(
			"fence driver name:%s timeline name:%s seqno:0x%llx timeline:%s signaled:0x%x\n",
			fence->ops->get_driver_name(fence),
			fence->ops->get_timeline_name(fence),
			fence->seqno, timeline_str,
			fence->ops->signaled ?
				fence->ops->signaled(fence) : 0xffffffff);
	}

	return rc;
}

uint32_t sde_sync_get_name_prefix(void *fence)
{
	const char *name;
	uint32_t i, prefix;
	struct dma_fence *f = fence;

	if (!fence)
		return 0;

	name = f->ops->get_driver_name(f);
	if (!name)
		return 0;

	prefix = 0x0;
	for (i = 0; i < sizeof(uint32_t) && name[i]; ++i)
		prefix = (prefix << CHAR_BIT) | name[i];

	return prefix;
}

/**
 * struct sde_fence - release/retire fence structure
 * @fence: base fence structure
 * @name: name of each fence- it is fence timeline + commit_count
 * @fence_list: list to associated this fence on timeline/context
 * @fd: fd attached to this fence - debugging purpose.
 */
struct sde_fence {
	struct dma_fence base;
	struct sde_fence_context *ctx;
	char name[SDE_FENCE_NAME_SIZE];
	struct list_head	fence_list;
	int fd;
};

static struct kmem_cache *sde_fence_cache;

int sde_fence_cache_init(void)
{
	sde_fence_cache = KMEM_CACHE(sde_fence, SLAB_HWCACHE_ALIGN);
	if (!sde_fence_cache)
		return -ENOMEM;

	return 0;
}

void sde_fence_cache_destroy(void)
{
	kmem_cache_destroy(sde_fence_cache);
}

static void sde_fence_destroy(struct kref *kref)
{
	struct sde_fence_context *ctx;

	if (!kref) {
		SDE_ERROR("received invalid kref\n");
		return;
	}

	ctx = container_of(kref, struct sde_fence_context, kref);
	kfree(ctx);
}

static inline struct sde_fence *to_sde_fence(struct dma_fence *fence)
{
	return container_of(fence, struct sde_fence, base);
}

static const char *sde_fence_get_driver_name(struct dma_fence *fence)
{
	struct sde_fence *f = to_sde_fence(fence);

	return f->name;
}

static const char *sde_fence_get_timeline_name(struct dma_fence *fence)
{
	struct sde_fence *f = to_sde_fence(fence);

	return f->ctx->name;
}

static bool sde_fence_signaled(struct dma_fence *fence)
{
	struct sde_fence *f = to_sde_fence(fence);
	u32 done = READ_ONCE(f->ctx->done_count);
	bool status;

	status = ((int)((u32)fence->seqno - done) <= 0);
	SDE_DEBUG("status:%d fence seq:%llu and timeline:%u\n",
			status, fence->seqno, done);
	return status;
}

static bool sde_fence_enable_signaling(struct dma_fence *fence)
{
	return !sde_fence_signaled(fence);
}

static void sde_fence_release(struct dma_fence *fence)
{
	struct sde_fence *f;

	if (fence) {
		f = to_sde_fence(fence);
		kref_put(&f->ctx->kref, sde_fence_destroy);
		kmem_cache_free(sde_fence_cache, f);
	}
}

static void sde_fence_value_str(struct dma_fence *fence, char *str, int size)
{
	if (!fence || !str)
		return;

	snprintf(str, size, "%llu", fence->seqno);
}

static void sde_fence_timeline_value_str(struct dma_fence *fence, char *str,
		int size)
{
	struct sde_fence *f = to_sde_fence(fence);

	if (!fence || !f->ctx || !str)
		return;

	snprintf(str, size, "%u", READ_ONCE(f->ctx->done_count));
}

static struct dma_fence_ops sde_fence_ops = {
	.get_driver_name = sde_fence_get_driver_name,
	.get_timeline_name = sde_fence_get_timeline_name,
	.enable_signaling = sde_fence_enable_signaling,
	.signaled = sde_fence_signaled,
	.wait = dma_fence_default_wait,
	.release = sde_fence_release,
	.fence_value_str = sde_fence_value_str,
	.timeline_value_str = sde_fence_timeline_value_str,
};

/**
 * _sde_fence_create_fd - create fence object, copy fd to user, and install it
 * @fence_ctx: Timeline to associate with fence
 * @user_fd: User pointer where created fd will be written
 * @val: Timeline value at which to signal the fence
 * Return: File descriptor on success, or error code on error
 */
static int _sde_fence_create_fd(void *fence_ctx, uint64_t __user *user_fd,
		uint32_t val)
{
	struct sde_fence *sde_fence;
	struct sync_file *sync_file;
	signed int fd = -EINVAL;
	uint64_t fd_val;
	unsigned long flags;
	bool signaled = false;
	struct sde_fence_context *ctx = fence_ctx;

	if (!ctx || !user_fd) {
		SDE_ERROR("invalid context\n");
		goto exit;
	}

	sde_fence = kmem_cache_zalloc(sde_fence_cache, GFP_KERNEL);
	if (!sde_fence)
		return -ENOMEM;

	sde_fence->ctx = fence_ctx;
	snprintf(sde_fence->name, SDE_FENCE_NAME_SIZE, "sde_fence:%s:%u",
						sde_fence->ctx->name, val);
	dma_fence_init(&sde_fence->base, &sde_fence_ops, &ctx->lock,
		ctx->context, val);
	INIT_LIST_HEAD(&sde_fence->fence_list);
	kref_get(&ctx->kref);

	/* create fd */
	fd = get_unused_fd_flags(0);
	if (fd < 0) {
		SDE_ERROR("failed to get_unused_fd_flags(), %s\n",
							sde_fence->name);
		dma_fence_put(&sde_fence->base);
		goto exit;
	}

	/* create fence */
	sync_file = sync_file_create(&sde_fence->base);
	if (sync_file == NULL) {
		put_unused_fd(fd);
		fd = -EINVAL;
		SDE_ERROR("couldn't create fence, %s\n", sde_fence->name);
		dma_fence_put(&sde_fence->base);
		goto exit;
	}

	fd_val = fd;
	if (copy_to_user(user_fd, &fd_val, sizeof(uint64_t))) {
		SDE_ERROR("copy to user failed, %s\n", sde_fence->name);
		put_unused_fd(fd);
		fput(sync_file->file);
		dma_fence_put(&sde_fence->base);
		return -EFAULT;
	}

	sde_fence->fd = fd;

	spin_lock(&ctx->list_lock);
	spin_lock_irqsave(&ctx->lock, flags);
	if (sde_fence_signaled(&sde_fence->base)) {
		dma_fence_signal_locked(&sde_fence->base);
		signaled = true;
	} else {
		list_add_tail(&sde_fence->fence_list, &ctx->fence_list_head);
	}
	spin_unlock_irqrestore(&ctx->lock, flags);
	spin_unlock(&ctx->list_lock);

	if (signaled)
		dma_fence_put(&sde_fence->base);

	fd_install(fd, sync_file->file);

exit:
	return fd;
}

struct sde_fence_context *sde_fence_init(const char *name, uint32_t drm_id)
{
	struct sde_fence_context *ctx;

	if (!name) {
		SDE_ERROR("invalid argument(s)\n");
		return ERR_PTR(-EINVAL);
	}

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);

	if (!ctx) {
		SDE_ERROR("failed to alloc fence ctx\n");
		return ERR_PTR(-ENOMEM);
	}

	strlcpy(ctx->name, name, ARRAY_SIZE(ctx->name));
	ctx->drm_id = drm_id;
	kref_init(&ctx->kref);
	ctx->context = dma_fence_context_alloc(1);

	spin_lock_init(&ctx->lock);
	spin_lock_init(&ctx->list_lock);
	INIT_LIST_HEAD(&ctx->fence_list_head);

	return ctx;
}

void sde_fence_deinit(struct sde_fence_context *ctx)
{
	if (!ctx) {
		SDE_ERROR("invalid fence\n");
		return;
	}

	kref_put(&ctx->kref, sde_fence_destroy);
}

void sde_fence_prepare(struct sde_fence_context *ctx)
{
	unsigned long flags;

	if (!ctx) {
		SDE_ERROR("invalid argument(s), fence %pK\n", ctx);
	} else {
		spin_lock_irqsave(&ctx->lock, flags);
		++ctx->commit_count;
		spin_unlock_irqrestore(&ctx->lock, flags);
	}
}

int sde_fence_create(struct sde_fence_context *ctx, uint64_t __user *val,
							uint32_t offset)
{
	uint32_t trigger_value;
	unsigned int commit_count;
	int fd, rc = -EINVAL;
	unsigned long flags;

	if (!ctx || !val) {
		SDE_ERROR("invalid argument(s), fence %d, pval %d\n",
				ctx != NULL, val != NULL);
		return rc;
	}

	/*
	 * Allow created fences to have a constant offset with respect
	 * to the timeline. This allows us to delay the fence signalling
	 * w.r.t. the commit completion (e.g., an offset of +1 would
	 * cause fences returned during a particular commit to signal
	 * after an additional delay of one commit, rather than at the
	 * end of the current one.
	 */
	spin_lock_irqsave(&ctx->lock, flags);
	commit_count = ctx->commit_count;
	trigger_value = commit_count + offset;
	spin_unlock_irqrestore(&ctx->lock, flags);

	fd = _sde_fence_create_fd(ctx, val, trigger_value);
	SDE_DEBUG("fd:%d trigger:%u commit:%u offset:%u\n",
			fd, trigger_value, commit_count, offset);

	SDE_EVT32(ctx->drm_id, trigger_value, fd);
	rc = (fd >= 0) ? 0 : fd;

	return rc;
}

void sde_fence_signal(struct sde_fence_context *ctx, ktime_t ts,
		enum sde_fence_event fence_event)
{
	unsigned long flags;
	struct sde_fence *fc, *next;
	LIST_HEAD(signaled_list);
	bool error = (fence_event == SDE_FENCE_SIGNAL_ERROR);
	unsigned int done_count, commit_count;

	if (!ctx) {
		SDE_ERROR("invalid ctx, %pK\n", ctx);
		return;
	}

	kref_get(&ctx->kref);
	spin_lock(&ctx->list_lock);
	spin_lock_irqsave(&ctx->lock, flags);
	if (fence_event == SDE_FENCE_RESET_TIMELINE) {
		if ((int)(ctx->done_count - ctx->commit_count) < 0) {
			SDE_DEBUG(
			  "timeline reset attempt! done count:%u commit:%u\n",
				ctx->done_count, ctx->commit_count);
			WRITE_ONCE(ctx->done_count, ctx->commit_count);
			SDE_EVT32(ctx->drm_id, ctx->done_count,
				ctx->commit_count, ktime_to_us(ts),
				fence_event, SDE_EVTLOG_FUNC_CASE1);
		} else {
			spin_unlock_irqrestore(&ctx->lock, flags);
			spin_unlock(&ctx->list_lock);
			kref_put(&ctx->kref, sde_fence_destroy);
			return;
		}
	} else if ((int)(ctx->done_count - ctx->commit_count) < 0) {
		WRITE_ONCE(ctx->done_count, ctx->done_count + 1);
		SDE_DEBUG("fence_signal:done count:%u commit count:%u\n",
					ctx->done_count, ctx->commit_count);
	} else {
		done_count = ctx->done_count;
		commit_count = ctx->commit_count;
		SDE_EVT32(ctx->drm_id, done_count, commit_count,
			ktime_to_us(ts), fence_event, SDE_EVTLOG_FATAL);
		spin_unlock_irqrestore(&ctx->lock, flags);
		spin_unlock(&ctx->list_lock);
		SDE_ERROR("extra signal attempt! done count:%u commit:%u\n",
					done_count, commit_count);
		kref_put(&ctx->kref, sde_fence_destroy);
		return;
	}

	done_count = ctx->done_count;
	commit_count = ctx->commit_count;

	list_for_each_entry_safe(fc, next, &ctx->fence_list_head, fence_list) {
		if (test_bit(DMA_FENCE_FLAG_SIGNALED_BIT, &fc->base.flags)) {
			list_move_tail(&fc->fence_list, &signaled_list);
		} else if (sde_fence_signaled(&fc->base)) {
			if (error)
				dma_fence_set_error(&fc->base, -EBUSY);
			dma_fence_signal_locked(&fc->base);
			list_move_tail(&fc->fence_list, &signaled_list);
		}
	}
	spin_unlock_irqrestore(&ctx->lock, flags);
	spin_unlock(&ctx->list_lock);

	SDE_EVT32(ctx->drm_id, done_count, commit_count, ktime_to_us(ts));

	list_for_each_entry_safe(fc, next, &signaled_list, fence_list) {
		list_del_init(&fc->fence_list);
		dma_fence_put(&fc->base);
	}

	kref_put(&ctx->kref, sde_fence_destroy);
}

void sde_fence_timeline_status(struct sde_fence_context *ctx,
					struct drm_mode_object *drm_obj)
{
	char *obj_name;

	if (!ctx || !drm_obj) {
		SDE_ERROR("invalid input params\n");
		return;
	}

	switch (drm_obj->type) {
	case DRM_MODE_OBJECT_CRTC:
		obj_name = "crtc";
		break;
	case DRM_MODE_OBJECT_CONNECTOR:
		obj_name = "connector";
		break;
	default:
		obj_name = "unknown";
		break;
	}

	SDE_ERROR("drm obj:%s id:%d type:0x%x done_count:%u commit_count:%u\n",
		obj_name, drm_obj->id, drm_obj->type, READ_ONCE(ctx->done_count),
		READ_ONCE(ctx->commit_count));
}

void sde_fence_list_dump(struct dma_fence *fence, struct seq_file **s)
{
	char timeline_str[TIMELINE_VAL_LENGTH];

	timeline_str[0] = '\0';
	if (fence->ops->timeline_value_str)
		fence->ops->timeline_value_str(fence,
		timeline_str, TIMELINE_VAL_LENGTH);

	seq_printf(*s, "fence name:%s timeline name:%s seqno:0x%llx timeline:%s signaled:0x%x\n",
		fence->ops->get_driver_name(fence),
		fence->ops->get_timeline_name(fence),
		fence->seqno, timeline_str,
		fence->ops->signaled ?
		fence->ops->signaled(fence) : 0xffffffff);
}

void sde_debugfs_timeline_dump(struct sde_fence_context *ctx,
		struct drm_mode_object *drm_obj, struct seq_file **s)
{
	char *obj_name;
	struct sde_fence *fc, *next;
	struct dma_fence *fence;

	if (!ctx || !drm_obj) {
		SDE_ERROR("invalid input params\n");
		return;
	}

	switch (drm_obj->type) {
	case DRM_MODE_OBJECT_CRTC:
		obj_name = "crtc";
		break;
	case DRM_MODE_OBJECT_CONNECTOR:
		obj_name = "connector";
		break;
	default:
		obj_name = "unknown";
		break;
	}

	seq_printf(*s, "drm obj:%s id:%d type:0x%x done_count:%u commit_count:%u\n",
		obj_name, drm_obj->id, drm_obj->type, READ_ONCE(ctx->done_count),
		READ_ONCE(ctx->commit_count));

	spin_lock(&ctx->list_lock);
	list_for_each_entry_safe(fc, next, &ctx->fence_list_head, fence_list) {
		fence = &fc->base;
		sde_fence_list_dump(fence, s);
	}
	spin_unlock(&ctx->list_lock);
}
