// SPDX-License-Identifier: GPL-2.0-only
/*
 * msm-5.4 adsprpc ABI on top of the upstream FastRPC driver.
 *
 * Vendor userspace built for msm-5.4 kernels (libadsprpc and friends:
 * adsprpcd, cdsprpcd, sscrpcd, the audio and camera HALs) talks to the DSPs
 * through /dev/adsprpc-smd (domain chosen per fd with FASTRPC_IOCTL_GETINFO)
 * or /dev/{a,m,s,c}dsprpc-smd, using the msm-5.4 ioctl numbers and structs
 * (drivers/char/adsprpc_shared.h). The wire protocol to the DSP is the same
 * as upstream's, so this file only translates the ioctl ABI and leaves
 * sessions, SMMU mappings and the GLINK transport to fastrpc.c, which
 * includes it.
 *
 * Only 64-bit userspace is handled (no compat_ioctl).
 */

#define ADSPRPC_IOCTL_INVOKE		_IOWR('R', 1, struct adsprpc_invoke)
#define ADSPRPC_IOCTL_MMAP		_IOWR('R', 2, struct adsprpc_mmap)
#define ADSPRPC_IOCTL_MUNMAP		_IOWR('R', 3, struct adsprpc_munmap)
#define ADSPRPC_IOCTL_INVOKE_FD		_IOWR('R', 4, struct adsprpc_invoke_fd)
#define ADSPRPC_IOCTL_SETMODE		_IOWR('R', 5, u32)
#define ADSPRPC_IOCTL_INIT		_IOWR('R', 6, struct adsprpc_init)
#define ADSPRPC_IOCTL_INVOKE_ATTRS	_IOWR('R', 7, struct adsprpc_invoke_attrs)
#define ADSPRPC_IOCTL_GETINFO		_IOWR('R', 8, u32)
#define ADSPRPC_IOCTL_INIT_ATTRS	_IOWR('R', 10, struct adsprpc_init_attrs)
#define ADSPRPC_IOCTL_INVOKE_CRC	_IOWR('R', 11, struct adsprpc_invoke_crc)
#define ADSPRPC_IOCTL_CONTROL		_IOWR('R', 12, struct adsprpc_control)
#define ADSPRPC_IOCTL_MUNMAP_FD		_IOWR('R', 13, struct adsprpc_munmap_fd)
#define ADSPRPC_IOCTL_MMAP_64		_IOWR('R', 14, struct adsprpc_mmap)
#define ADSPRPC_IOCTL_MUNMAP_64		_IOWR('R', 15, struct adsprpc_munmap)
#define ADSPRPC_IOCTL_GET_DSP_INFO	_IOWR('R', 17, struct adsprpc_capability)
#define ADSPRPC_IOCTL_INVOKE2		_IOWR('R', 18, struct adsprpc_invoke2)
#define ADSPRPC_IOCTL_MEM_MAP		_IOWR('R', 19, struct adsprpc_mem_map)
#define ADSPRPC_IOCTL_MEM_UNMAP		_IOWR('R', 20, struct adsprpc_mem_unmap)
#define ADSPRPC_IOCTL_INVOKE_PERF	_IOWR('R', 21, struct adsprpc_invoke_perf)

#define ADSPRPC_INIT_ATTACH		0
#define ADSPRPC_INIT_CREATE		1
#define ADSPRPC_INIT_CREATE_STATIC	2
#define ADSPRPC_INIT_ATTACH_SENSORS	3

/*
 * msm-5.4 per-buffer attributes (adsprpc_shared.h). Bit 0 is
 * FASTRPC_ATTR_NOVA there but FASTRPC_ATTR_SECUREMAP upstream; msm-5.4
 * has no secure-map attribute (it maps ION_FLAG_SECURE buffers on its
 * secure context bank and never hyp-assigns per map on the CDSP).
 */
#define ADSPRPC_ATTR_NOVA		0x1
/* DMA handle passed to the DSP by physical address, no SMMU mapping */
#define ADSPRPC_ATTR_NOMAP		0x10

#define ADSPRPC_CONTROL_KALLOC		3
#define ADSPRPC_CONTROL_WAKELOCK	4
#define ADSPRPC_CONTROL_PM		5
/* msm-5.4 MAX_PM_TIMEOUT_MS */
#define ADSPRPC_MAX_PM_TIMEOUT_MS	50

/* union remote_arg as seen by 64-bit userspace */
struct adsprpc_remote_arg {
	u64 pv;
	u64 len;
};

struct adsprpc_invoke {
	u32 handle;
	u32 sc;
	u64 pra;
};

struct adsprpc_invoke_fd {
	struct adsprpc_invoke inv;
	u64 fds;
};

struct adsprpc_invoke_attrs {
	struct adsprpc_invoke inv;
	u64 fds;
	u64 attrs;
};

struct adsprpc_invoke_crc {
	struct adsprpc_invoke inv;
	u64 fds;
	u64 attrs;
	u64 crc;
};

struct adsprpc_invoke_perf {
	struct adsprpc_invoke inv;
	u64 fds;
	u64 attrs;
	u64 crc;
	u64 perf_kernel;
	u64 perf_dsp;
};

struct adsprpc_invoke2 {
	u32 req;
	u64 invparam;
	u32 size;
	s32 err;
};

struct adsprpc_init {
	u32 flags;
	u64 file;
	u32 filelen;
	s32 filefd;
	u64 mem;
	u32 memlen;
	s32 memfd;
};

struct adsprpc_init_attrs {
	struct adsprpc_init init;
	s32 attrs;
	u32 siglen;
};

struct adsprpc_mmap {
	s32 fd;
	u32 flags;
	u64 vaddrin;
	u64 size;
	u64 vaddrout;
};

struct adsprpc_munmap {
	u64 vaddrout;
	u64 size;
};

struct adsprpc_munmap_fd {
	s32 fd;
	u32 flags;
	u64 va;
	s64 len;
};

struct adsprpc_mem_map {
	s32 version;
	union {
		struct {
			s32 fd;
			s32 offset;
			u32 flags;
			s32 attrs;
			u64 vaddrin;
			u64 length;
			u64 vaddrout;
		} m;
		s32 reserved[14];
	};
};

struct adsprpc_mem_unmap {
	s32 version;
	union {
		struct {
			s32 fd;
			u64 vaddr;
			u64 length;
		} um;
		s32 reserved[10];
	};
};

struct adsprpc_control {
	u32 req;
	union {
		struct {
			u32 enable;
			u32 latency;
		} lp;
		u32 kalloc_support;
		u32 wakelock_enable;
		u32 pm_timeout;
	};
};

struct adsprpc_capability {
	u32 domain;
	u32 attribute_id;
	u32 capability;
};

/* Channels by domain id, set while the DSP's FastRPC GLINK channel is up */
static struct fastrpc_channel_ctx *adsprpc_cctx[FASTRPC_DEV_MAX];
static DEFINE_MUTEX(adsprpc_cctx_lock);
static DECLARE_WAIT_QUEUE_HEAD(adsprpc_cctx_wq);

/*
 * How long binding waits for a DSP's channel to come up. The vendor daemons
 * retry a failed open/GETINFO after 25-100 ms; making them wait for the DSP
 * instead keeps their retry loops from spinning while it boots or is down.
 */
#define ADSPRPC_BIND_WAIT	(10 * HZ)

static void adsprpc_channel_set(int domain_id, struct fastrpc_channel_ctx *cctx)
{
	if (domain_id < 0 || domain_id >= FASTRPC_DEV_MAX)
		return;
	mutex_lock(&adsprpc_cctx_lock);
	adsprpc_cctx[domain_id] = cctx;
	mutex_unlock(&adsprpc_cctx_lock);
	wake_up_all(&adsprpc_cctx_wq);
}

static bool adsprpc_channel_up(int domain_id)
{
	return READ_ONCE(adsprpc_cctx[domain_id]) != NULL;
}

struct adsprpc_node {
	struct miscdevice miscdev;
	int domain_id;		/* -1: chosen by GETINFO */
	bool secure;
};

static struct adsprpc_node adsprpc_nodes[] = {
	{ .miscdev.name = "adsprpc-smd",	.domain_id = -1 },
	{ .miscdev.name = "adsprpc-smd-secure",	.domain_id = -1, .secure = true },
	{ .miscdev.name = "mdsprpc-smd",	.domain_id = MDSP_DOMAIN_ID },
	{ .miscdev.name = "sdsprpc-smd",	.domain_id = SDSP_DOMAIN_ID },
	{ .miscdev.name = "cdsprpc-smd",	.domain_id = CDSP_DOMAIN_ID },
};

/* Bind an fd to a DSP channel: what fastrpc_device_open() does upstream */
static int adsprpc_bind(struct fastrpc_user *fl, int domain_id)
{
	struct fastrpc_channel_ctx *cctx;
	unsigned long flags;

	if (fl->cctx)
		return fl->cctx->domain_id == domain_id ? 0 : -EBUSY;

	if (domain_id < 0 || domain_id >= FASTRPC_DEV_MAX)
		return -ECHRNG;

	if (!adsprpc_channel_up(domain_id) &&
	    wait_event_interruptible_timeout(adsprpc_cctx_wq,
					     adsprpc_channel_up(domain_id),
					     ADSPRPC_BIND_WAIT) < 0)
		return -ERESTARTSYS;

	mutex_lock(&adsprpc_cctx_lock);
	cctx = adsprpc_cctx[domain_id];
	if (cctx)
		fastrpc_channel_ctx_get(cctx);
	mutex_unlock(&adsprpc_cctx_lock);
	if (!cctx)
		return -ENODEV;

	fl->sctx = fastrpc_session_alloc(cctx);
	if (!fl->sctx) {
		fastrpc_channel_ctx_put(cctx);
		return -EBUSY;
	}

	fl->cctx = cctx;
	spin_lock_irqsave(&cctx->lock, flags);
	list_add_tail(&fl->user, &cctx->users);
	spin_unlock_irqrestore(&cctx->lock, flags);

	return 0;
}

static int adsprpc_open(struct inode *inode, struct file *filp)
{
	struct adsprpc_node *node = container_of(filp->private_data,
						 struct adsprpc_node, miscdev);
	struct fastrpc_user *fl;
	int err;

	fl = kzalloc(sizeof(*fl), GFP_KERNEL);
	if (!fl)
		return -ENOMEM;

	spin_lock_init(&fl->lock);
	mutex_init(&fl->mutex);
	INIT_LIST_HEAD(&fl->pending);
	INIT_LIST_HEAD(&fl->maps);
	INIT_LIST_HEAD(&fl->mmaps);
	INIT_LIST_HEAD(&fl->user);
	/* Dropped in fastrpc_device_release(), as for fastrpc_device_open() */
	kref_init(&fl->refcount);
	fl->tgid = current->tgid;
	fl->is_secure_dev = node->secure;
	filp->private_data = fl;

	if (node->domain_id >= 0) {
		err = adsprpc_bind(fl, node->domain_id);
		if (err) {
			mutex_destroy(&fl->mutex);
			kfree(fl);
			filp->private_data = NULL;
			return err;
		}
	}

	return 0;
}

static int adsprpc_release(struct inode *inode, struct file *filp)
{
	struct fastrpc_user *fl = filp->private_data;

	if (!fl)
		return 0;

	if (fl->cctx)
		return fastrpc_device_release(inode, filp);

	mutex_destroy(&fl->mutex);
	kfree(fl);
	filp->private_data = NULL;

	return 0;
}

static int adsprpc_invoke(struct fastrpc_user *fl, unsigned int cmd,
			  void __user *argp)
{
	struct adsprpc_invoke_perf inv = { };
	struct adsprpc_remote_arg *ra = NULL;
	struct fastrpc_invoke_args *args = NULL;
	s32 *fds = NULL;
	u32 *attrs = NULL;
	size_t size;
	u32 i, n;
	int err;

	switch (cmd) {
	case ADSPRPC_IOCTL_INVOKE:
		size = sizeof(struct adsprpc_invoke);
		break;
	case ADSPRPC_IOCTL_INVOKE_FD:
		size = sizeof(struct adsprpc_invoke_fd);
		break;
	case ADSPRPC_IOCTL_INVOKE_ATTRS:
		size = sizeof(struct adsprpc_invoke_attrs);
		break;
	case ADSPRPC_IOCTL_INVOKE_CRC:
		size = sizeof(struct adsprpc_invoke_crc);
		break;
	default:
		size = sizeof(struct adsprpc_invoke_perf);
		break;
	}

	if (copy_from_user(&inv, argp, size))
		return -EFAULT;

	n = REMOTE_SCALARS_LENGTH(inv.inv.sc);
	if (n) {
		ra = kcalloc(n, sizeof(*ra), GFP_KERNEL);
		args = kcalloc(n, sizeof(*args), GFP_KERNEL);
		if (!ra || !args) {
			err = -ENOMEM;
			goto out;
		}
		if (copy_from_user(ra, u64_to_user_ptr(inv.inv.pra), n * sizeof(*ra))) {
			err = -EFAULT;
			goto out;
		}
		if (inv.fds) {
			fds = memdup_user(u64_to_user_ptr(inv.fds), n * sizeof(*fds));
			if (IS_ERR(fds)) {
				err = PTR_ERR(fds);
				fds = NULL;
				goto out;
			}
		}
		if (inv.attrs) {
			attrs = memdup_user(u64_to_user_ptr(inv.attrs), n * sizeof(*attrs));
			if (IS_ERR(attrs)) {
				err = PTR_ERR(attrs);
				attrs = NULL;
				goto out;
			}
		}
		for (i = 0; i < n; i++) {
			args[i].ptr = ra[i].pv;
			args[i].length = ra[i].len;
			args[i].fd = fds ? fds[i] : -1;
			/*
			 * only NOVA (get_args()) and NOMAP (DMA handles,
			 * fastrpc_map_attach()) change what the kernel does
			 */
			args[i].attr = 0;
			if (attrs && (attrs[i] & ADSPRPC_ATTR_NOVA))
				args[i].attr |= FASTRPC_ATTR_NOVA;
			if (attrs && (attrs[i] & ADSPRPC_ATTR_NOMAP))
				args[i].attr |= FASTRPC_ATTR_NOMAP;
		}
	}

	err = fastrpc_internal_invoke(fl, false, inv.inv.handle, inv.inv.sc, args);
out:
	kfree(attrs);
	kfree(fds);
	kfree(args);
	kfree(ra);

	return err;
}

static int adsprpc_init(struct fastrpc_user *fl, unsigned int cmd, void __user *argp)
{
	struct adsprpc_init_attrs ia = { };

	if (copy_from_user(&ia, argp, cmd == ADSPRPC_IOCTL_INIT_ATTRS ?
			   sizeof(ia) : sizeof(ia.init)))
		return -EFAULT;

	switch (ia.init.flags) {
	case ADSPRPC_INIT_ATTACH:
		return fastrpc_init_attach(fl, ROOT_PD);
	case ADSPRPC_INIT_ATTACH_SENSORS:
		return fastrpc_init_attach(fl, SENSORS_PD);
	case ADSPRPC_INIT_CREATE: {
		struct fastrpc_init_create init = {
			.filelen = ia.init.filelen,
			.filefd = ia.init.filefd,
			.attrs = ia.attrs,
			.siglen = ia.siglen,
			.file = ia.init.file,
		};

		return fastrpc_init_create_process_k(fl, &init);
	}
	case ADSPRPC_INIT_CREATE_STATIC: {
		struct fastrpc_init_create_static init = {
			.namelen = ia.init.filelen,
			.memlen = ia.init.memlen,
			.name = ia.init.file,
		};

		return fastrpc_init_create_static_process_k(fl, &init);
	}
	default:
		return -ENOTTY;
	}
}

/* msm-5.4 FASTRPC_IOCTL_MMAP with an fd: map that buffer into the user PD */
static int adsprpc_mmap_fd(struct fastrpc_user *fl, struct adsprpc_mmap *req)
{
	struct fastrpc_invoke_args args[3] = { [0 ... 2] = { 0 } };
	struct fastrpc_mmap_req_msg req_msg;
	struct fastrpc_mmap_rsp_msg rsp_msg;
	struct fastrpc_phy_page pages;
	struct fastrpc_map *map = NULL;
	int err;

	err = fastrpc_map_create(fl, req->fd, req->size, 0, &map);
	if (err)
		return err;

	req_msg.pgid = fl->tgid;
	req_msg.flags = req->flags;
	req_msg.vaddr = req->vaddrin;
	req_msg.num = sizeof(pages);

	pages.addr = map->phys;
	pages.size = map->len;

	args[0].ptr = (u64)(uintptr_t)&req_msg;
	args[0].length = sizeof(req_msg);
	args[1].ptr = (u64)(uintptr_t)&pages;
	args[1].length = sizeof(pages);
	args[2].ptr = (u64)(uintptr_t)&rsp_msg;
	args[2].length = sizeof(rsp_msg);

	err = fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE,
				      FASTRPC_SCALARS(FASTRPC_RMID_INIT_MMAP, 2, 1),
				      args);
	if (err) {
		fastrpc_map_put(map);
		return err;
	}

	map->raddr = rsp_msg.vaddr;
	map->va = (void *)(uintptr_t)req->vaddrin;
	req->vaddrout = rsp_msg.vaddr;

	return 0;
}

static int adsprpc_mmap(struct fastrpc_user *fl, void __user *argp)
{
	struct adsprpc_mmap req;
	int err;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	if ((req.flags == ADSP_MMAP_ADD_PAGES ||
	     req.flags == ADSP_MMAP_REMOTE_HEAP_ADDR) && !req.vaddrin && req.fd < 0) {
		struct fastrpc_req_mmap up = {
			.fd = req.fd,
			.flags = req.flags,
			.vaddrin = req.vaddrin,
			.size = req.size,
		};
		struct fastrpc_buf *buf;

		err = fastrpc_req_mmap_k(fl, &up, &buf);
		if (err)
			return err;
		req.vaddrout = up.vaddrout;
		if (copy_to_user(argp, &req, sizeof(req))) {
			if (fastrpc_req_munmap_impl(fl, buf))
				fastrpc_mmap_list_add(fl, buf);
			return -EFAULT;
		}
		fastrpc_mmap_list_add(fl, buf);
		return 0;
	}

	if (req.fd < 0)
		return -EINVAL;

	err = adsprpc_mmap_fd(fl, &req);
	if (err)
		return err;

	if (copy_to_user(argp, &req, sizeof(req)))
		return -EFAULT;

	return 0;
}

static int adsprpc_munmap(struct fastrpc_user *fl, void __user *argp)
{
	struct fastrpc_invoke_args args[1] = { [0] = { 0 } };
	struct fastrpc_munmap_req_msg req_msg;
	struct fastrpc_map *map = NULL, *iter, *m;
	struct fastrpc_buf *buf, *b;
	struct adsprpc_munmap req;
	bool is_buf = false;
	int err;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	spin_lock(&fl->lock);
	list_for_each_entry_safe(buf, b, &fl->mmaps, node) {
		if (buf->raddr == req.vaddrout && buf->size == req.size) {
			is_buf = true;
			break;
		}
	}
	if (!is_buf) {
		list_for_each_entry_safe(iter, m, &fl->maps, node) {
			if (iter->raddr && iter->raddr == req.vaddrout) {
				map = iter;
				break;
			}
		}
	}
	spin_unlock(&fl->lock);

	if (is_buf) {
		struct fastrpc_req_munmap up = {
			.vaddrout = req.vaddrout,
			.size = req.size,
		};

		return fastrpc_req_munmap_k(fl, &up);
	}

	if (!map)
		return -EINVAL;

	req_msg.pgid = fl->tgid;
	req_msg.vaddr = map->raddr;
	req_msg.size = map->len;
	args[0].ptr = (u64)(uintptr_t)&req_msg;
	args[0].length = sizeof(req_msg);

	err = fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE,
				      FASTRPC_SCALARS(FASTRPC_RMID_INIT_MUNMAP, 1, 0),
				      args);
	if (err)
		return err;

	fastrpc_map_put(map);

	return 0;
}

/* Drop the kernel's mapping of an fd without telling the DSP */
static int adsprpc_munmap_fd(struct fastrpc_user *fl, void __user *argp)
{
	struct fastrpc_map *map = NULL, *iter, *m;
	struct adsprpc_munmap_fd req;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	spin_lock(&fl->lock);
	list_for_each_entry_safe(iter, m, &fl->maps, node) {
		if (iter->fd == req.fd) {
			map = iter;
			break;
		}
	}
	spin_unlock(&fl->lock);

	if (!map)
		return -EINVAL;

	fastrpc_map_put(map);

	return 0;
}

static int adsprpc_mem_map(struct fastrpc_user *fl, void __user *argp)
{
	struct adsprpc_mem_map req;
	struct fastrpc_mem_map up = { };
	int err;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	up.fd = req.m.fd;
	up.offset = req.m.offset;
	up.flags = req.m.flags;
	up.attrs = req.m.attrs;
	up.vaddrin = req.m.vaddrin;
	up.length = req.m.length;

	err = fastrpc_req_mem_map_k(fl, &up);
	if (err)
		return err;

	req.m.vaddrout = up.vaddrout;
	if (copy_to_user(argp, &req, sizeof(req))) {
		struct fastrpc_mem_unmap um = {
			.fd = up.fd,
			.vaddr = up.vaddrout,
			.length = up.length,
		};

		fastrpc_req_mem_unmap_impl(fl, &um);
		return -EFAULT;
	}

	return 0;
}

static int adsprpc_mem_unmap(struct fastrpc_user *fl, void __user *argp)
{
	struct adsprpc_mem_unmap req;
	struct fastrpc_mem_unmap um = { };

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	um.fd = req.um.fd;
	um.vaddr = req.um.vaddr;
	um.length = req.um.length;

	return fastrpc_req_mem_unmap_impl(fl, &um);
}

static int adsprpc_control(struct fastrpc_user *fl, void __user *argp)
{
	struct adsprpc_control ctrl;

	if (copy_from_user(&ctrl, argp, sizeof(ctrl)))
		return -EFAULT;

	/* Upstream allocates the user PD's init memory in the kernel */
	if (ctrl.req == ADSPRPC_CONTROL_KALLOC) {
		ctrl.kalloc_support = 1;
		if (copy_to_user(argp, &ctrl, sizeof(ctrl)))
			return -EFAULT;
	}

	/* As msm-5.4: wakelock control, then timed wakeups per DSP response */
	if (ctrl.req == ADSPRPC_CONTROL_WAKELOCK) {
		fl->wake_enable = !!ctrl.wakelock_enable;
		if (!fl->ws_timeout)
			fl->ws_timeout = ADSPRPC_MAX_PM_TIMEOUT_MS;
	} else if (ctrl.req == ADSPRPC_CONTROL_PM) {
		if (!fl->wake_enable)
			return -EACCES;
		fl->ws_timeout = min_t(u32, ctrl.pm_timeout,
				       ADSPRPC_MAX_PM_TIMEOUT_MS);
		if (fl->cctx->wake_source)
			pm_wakeup_ws_event(fl->cctx->wake_source,
					   fl->ws_timeout, true);
	}

	/* Latency votes: nothing to do here */
	return 0;
}

static int adsprpc_get_dsp_info(struct fastrpc_user *fl, void __user *argp)
{
	struct fastrpc_ioctl_capability cap = { };
	struct adsprpc_capability req;
	int err;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	if (req.domain >= FASTRPC_DEV_MAX || req.domain == MDSP_DOMAIN_ID ||
	    req.attribute_id >= FASTRPC_MAX_DSP_ATTRIBUTES)
		return -EINVAL;

	if (!fl->cctx) {
		err = adsprpc_bind(fl, req.domain);
		if (err)
			return err;
	}

	cap.domain = req.domain;
	cap.attribute_id = req.attribute_id;
	err = fastrpc_get_info_from_kernel(&cap, fl);
	if (err)
		return err;

	req.capability = cap.capability;
	if (copy_to_user(argp, &req, sizeof(req)))
		return -EFAULT;

	return 0;
}

static long adsprpc_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct fastrpc_user *fl = file->private_data;
	void __user *argp = (void __user *)arg;
	u32 info;
	int err;

	switch (cmd) {
	case ADSPRPC_IOCTL_GETINFO:
		if (get_user(info, (u32 __user *)argp))
			return -EFAULT;
		err = adsprpc_bind(fl, info);
		if (err)
			return err;
		/*
		 * bit 0: the session sits behind an SMMU. msm-5.4 reports 0
		 * for the SLPI, whose channel has no context bank; libadsprpc
		 * then allocates its buffers from the contiguous ADSP ION
		 * heap, the pool the SLPI may access.
		 */
		return put_user(fl->sctx->sid ? 1 : 0, (u32 __user *)argp);
	case ADSPRPC_IOCTL_SETMODE:
		/* Parallel/serial/profile/session modes: upstream has one model */
		return 0;
	case ADSPRPC_IOCTL_CONTROL:
		return adsprpc_control(fl, argp);
	case ADSPRPC_IOCTL_GET_DSP_INFO:
		return adsprpc_get_dsp_info(fl, argp);
	case ADSPRPC_IOCTL_INVOKE2:
		return -ENOTTY;
	}

	if (!fl->cctx)
		return -EBADFD;

	switch (cmd) {
	case ADSPRPC_IOCTL_INVOKE:
	case ADSPRPC_IOCTL_INVOKE_FD:
	case ADSPRPC_IOCTL_INVOKE_ATTRS:
	case ADSPRPC_IOCTL_INVOKE_CRC:
	case ADSPRPC_IOCTL_INVOKE_PERF:
		return adsprpc_invoke(fl, cmd, argp);
	case ADSPRPC_IOCTL_INIT:
	case ADSPRPC_IOCTL_INIT_ATTRS:
		return adsprpc_init(fl, cmd, argp);
	case ADSPRPC_IOCTL_MMAP:
	case ADSPRPC_IOCTL_MMAP_64:
		return adsprpc_mmap(fl, argp);
	case ADSPRPC_IOCTL_MUNMAP:
	case ADSPRPC_IOCTL_MUNMAP_64:
		return adsprpc_munmap(fl, argp);
	case ADSPRPC_IOCTL_MUNMAP_FD:
		return adsprpc_munmap_fd(fl, argp);
	case ADSPRPC_IOCTL_MEM_MAP:
		return adsprpc_mem_map(fl, argp);
	case ADSPRPC_IOCTL_MEM_UNMAP:
		return adsprpc_mem_unmap(fl, argp);
	default:
		return -ENOTTY;
	}
}

static const struct file_operations adsprpc_fops = {
	.owner = THIS_MODULE,
	.open = adsprpc_open,
	.release = adsprpc_release,
	.unlocked_ioctl = adsprpc_ioctl,
};

static int adsprpc_register(void)
{
	int i, err;

	for (i = 0; i < ARRAY_SIZE(adsprpc_nodes); i++) {
		adsprpc_nodes[i].miscdev.minor = MISC_DYNAMIC_MINOR;
		adsprpc_nodes[i].miscdev.fops = &adsprpc_fops;
		adsprpc_nodes[i].miscdev.mode = adsprpc_nodes[i].secure ? 0644 : 0664;
		err = misc_register(&adsprpc_nodes[i].miscdev);
		if (err) {
			while (--i >= 0)
				misc_deregister(&adsprpc_nodes[i].miscdev);
			return err;
		}
	}

	return 0;
}

static void adsprpc_unregister(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(adsprpc_nodes); i++)
		misc_deregister(&adsprpc_nodes[i].miscdev);
}
