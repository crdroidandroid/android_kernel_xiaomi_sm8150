/* drivers/misc/uid_sys_stats.c
 *
 * Copyright (C) 2014 - 2015 Google, Inc.
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

#include <linux/atomic.h>
#include <linux/err.h>
#include <linux/hashtable.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/llist.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/sched/cputime.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/spinlock_types.h>
#include <linux/pm_qos.h>
#include <trace/hooks/power.h>
#include <trace/events/sched.h>

#define UID_HASH_BITS	10
#define UID_HASH_NUMS	(1 << UID_HASH_BITS)
DECLARE_HASHTABLE(hash_table, UID_HASH_BITS);
/* uid_lock[bkt] ensure consistency of hash_table[bkt] */
spinlock_t uid_lock[UID_HASH_NUMS];
/* Serializes uid_io_show(), which owns uid_entry->io_curr and snap_*. */
static DEFINE_MUTEX(uid_io_lock);
/* Size of the last /proc/uid_io/stats output, used to size the next read. */
static size_t uid_io_size_hint = SZ_16K;
/* Serializes work_usw drains across kworker and procfs readers/writers. */
static DEFINE_MUTEX(usw_lock);
/* Source of unique uid_entry IDs, so a re-registered UID is never mistaken. */
static atomic64_t uid_entry_ids = ATOMIC64_INIT(0);
static void sync_work_usw(void);

#define for_each_bkt(bkt) \
	for (bkt = 0; bkt < HASH_SIZE(hash_table); bkt++)

/* iterate over all uid_entrys hashing to the same bkt */
#define for_each_uid_entry(uid_entry, bkt) \
	hlist_for_each_entry(uid_entry, &hash_table[bkt], hash)

#define for_each_uid_entry_safe(uid_entry, tmp, bkt) \
	hlist_for_each_entry_safe(uid_entry, tmp,\
			&hash_table[bkt], hash)

#define UPDATE_ANDROID_OEM_DATA(target, source, task, type) \
	trace_android_vh_update_uid_stats(target, source, task, type)

#ifdef CONFIG_ANDROID_VENDOR_OEM_DATA
#define OEM_DATA(x) ((x)->android_oem_data1)
#define OEM_DATA_PTR(x) (&(x)->android_oem_data1)
#else
static inline u64 *oem_data_ptr(void *x) { return NULL; }
#define OEM_DATA(x) 0
#define OEM_DATA_PTR(x) oem_data_ptr(x)
#endif

static struct proc_dir_entry *cpu_parent;
static struct proc_dir_entry *io_parent;
static struct proc_dir_entry *proc_parent;

struct io_stats {
	u64 read_bytes;
	u64 write_bytes;
	u64 rchar;
	u64 wchar;
	u64 fsync;
};

#define UID_STATE_FOREGROUND	0
#define UID_STATE_BACKGROUND	1
#define UID_STATE_TOTAL_LAST	2
#define UID_STATE_DEAD_TASKS	3
#define UID_STATE_SIZE		4

#define MAX_TASK_COMM_LEN 256

struct task_entry {
	char comm[MAX_TASK_COMM_LEN];
	pid_t pid;
	struct io_stats io[UID_STATE_SIZE];
	struct hlist_node hash;
};

/* Per-read progress of a uid_entry in uid_io_show(). */
enum uid_snap_state {
	UID_SNAP_NONE = 0,	/* not part of the current snapshot */
	UID_SNAP_READY,		/* io_curr filled by the task walk */
	UID_SNAP_COMMITTED,	/* io[] refreshed, ready to emit */
	UID_SNAP_EMITTED,	/* printed in this read */
};

struct uid_entry {
	uid_t uid;
	u64 utime;
	u64 stime;
	int state;
	/* Unique per registration; never reused across remove/re-register. */
	u64 id;
	/* Bumped under uid_lock on every task exit charged to this entry. */
	u32 exit_gen;
	/* Bumped under uid_lock on every I/O commit. */
	u32 io_gen;
	/* Only used by uid_io_show() under uid_io_lock. */
	u32 snap_exit_gen;
	u32 snap_io_gen;
	u8 snap_state;
	struct io_stats io_curr;
	struct io_stats io[UID_STATE_SIZE];
	struct hlist_node hash;
	struct rcu_head rcu;

	ANDROID_OEM_DATA(1);
};

static void init_hash_table_and_lock(void)
{
	int i;

	hash_init(hash_table);
	for (i = 0; i < UID_HASH_NUMS; i++)
		spin_lock_init(&uid_lock[i]);
}

static inline int uid_to_bkt(uid_t uid)
{
	return hash_min(uid, HASH_BITS(hash_table));
}

static inline int trylock_uid(uid_t uid)
{
	return spin_trylock(&uid_lock[uid_to_bkt(uid)]);
}

static inline void lock_uid(uid_t uid)
{
	spin_lock(&uid_lock[uid_to_bkt(uid)]);
}

static inline void unlock_uid(uid_t uid)
{
	spin_unlock(&uid_lock[uid_to_bkt(uid)]);
}

static inline void lock_uid_by_bkt(u32 bkt)
{
	spin_lock(&uid_lock[bkt]);
}

static inline void unlock_uid_by_bkt(u32 bkt)
{
	spin_unlock(&uid_lock[bkt]);
}

static u64 compute_write_bytes(const struct task_io_accounting *ioac)
{
	u64 cancelled = READ_ONCE(ioac->cancelled_write_bytes);
	u64 write_bytes = READ_ONCE(ioac->write_bytes);

	if (write_bytes <= cancelled)
		return 0;

	return write_bytes - cancelled;
}

static void compute_io_bucket_stats(struct io_stats *io_bucket,
					struct io_stats *io_curr,
					struct io_stats *io_last,
					struct io_stats *io_dead)
{
	/* tasks could switch to another uid group, but its io_last in the
	 * previous uid group could still be positive.
	 * therefore before each update, do an overflow check first
	 */
	int64_t delta;

	delta = io_curr->read_bytes + io_dead->read_bytes -
		io_last->read_bytes;
	io_bucket->read_bytes += delta > 0 ? delta : 0;
	delta = io_curr->write_bytes + io_dead->write_bytes -
		io_last->write_bytes;
	io_bucket->write_bytes += delta > 0 ? delta : 0;
	delta = io_curr->rchar + io_dead->rchar - io_last->rchar;
	io_bucket->rchar += delta > 0 ? delta : 0;
	delta = io_curr->wchar + io_dead->wchar - io_last->wchar;
	io_bucket->wchar += delta > 0 ? delta : 0;
	delta = io_curr->fsync + io_dead->fsync - io_last->fsync;
	io_bucket->fsync += delta > 0 ? delta : 0;

	io_last->read_bytes = io_curr->read_bytes;
	io_last->write_bytes = io_curr->write_bytes;
	io_last->rchar = io_curr->rchar;
	io_last->wchar = io_curr->wchar;
	io_last->fsync = io_curr->fsync;

	memset(io_dead, 0, sizeof(struct io_stats));
}

static struct uid_entry *find_uid_entry(uid_t uid)
{
	struct uid_entry *uid_entry;
	u32 bkt = uid_to_bkt(uid);

	for_each_uid_entry(uid_entry, bkt) {
		if (uid_entry->uid == uid)
			return uid_entry;
	}
	return NULL;
}

static struct uid_entry *find_uid_entry_rcu(uid_t uid)
{
	struct uid_entry *uid_entry;

	hash_for_each_possible_rcu(hash_table, uid_entry, hash, uid) {
		if (uid_entry->uid == uid)
			return uid_entry;
	}
	return NULL;
}

static struct uid_entry *find_or_register_uid(uid_t uid)
{
	struct uid_entry *uid_entry;

	uid_entry = find_uid_entry(uid);
	if (uid_entry)
		return uid_entry;

	uid_entry = kzalloc(sizeof(struct uid_entry), GFP_ATOMIC);
	if (!uid_entry)
		return NULL;

	uid_entry->uid = uid;
	uid_entry->id = atomic64_inc_return(&uid_entry_ids);
	hash_add_rcu(hash_table, &uid_entry->hash, uid);

	return uid_entry;
}

static void calc_uid_cputime(struct uid_entry *uid_entry,
			u64 *total_utime, u64 *total_stime, u64 *android_oem_data)
{
	struct user_namespace *user_ns = current_user_ns();
	struct task_struct *p, *t;
	u64 utime, stime;
	uid_t uid;

	rcu_read_lock();
	for_each_process(p) {
		uid = from_kuid_munged(user_ns, task_uid(p));

		if (uid != uid_entry->uid)
			continue;

		for_each_thread(p, t) {
			/* avoid double accounting of dying threads */
			if (!(t->flags & PF_EXITING)) {
				UPDATE_ANDROID_OEM_DATA(android_oem_data, NULL, t, 3);
				task_cputime_adjusted(t, &utime, &stime);
				*total_utime += utime;
				*total_stime += stime;
			}
		}
	}
	rcu_read_unlock();
}

static int uid_cputime_show(struct seq_file *m, void *v)
{
	struct uid_entry *uid_entry = NULL;
	u32 bkt;

	for_each_bkt(bkt) {
		lock_uid_by_bkt(bkt);
		for_each_uid_entry(uid_entry, bkt) {
			u64 total_utime = uid_entry->utime;
			u64 total_stime = uid_entry->stime;
			u64 android_oem_data = OEM_DATA(uid_entry);

			calc_uid_cputime(uid_entry, &total_utime,
				&total_stime, &android_oem_data);
			seq_printf(m, "%d: %llu %llu\n", uid_entry->uid,
				ktime_to_us(total_utime), ktime_to_us(total_stime));
			trace_android_vh_append_total_power(m, uid_entry->uid,
				total_utime, total_stime, android_oem_data);
		}
		unlock_uid_by_bkt(bkt);
	}

	return 0;
}

static int uid_cputime_open(struct inode *inode, struct file *file)
{
	return single_open(file, uid_cputime_show, pde_data(inode));
}

static const struct proc_ops uid_cputime_fops = {
	.proc_open	= uid_cputime_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int uid_remove_open(struct inode *inode, struct file *file)
{
	return single_open(file, NULL, NULL);
}

static ssize_t uid_remove_write(struct file *file,
			const char __user *buffer, size_t count, loff_t *ppos)
{
	char uids[128];
	char *start_uid, *end_uid = NULL;
	long int uid_start = 0, uid_end = 0;

	if (count >= sizeof(uids))
		count = sizeof(uids) - 1;

	if (copy_from_user(uids, buffer, count))
		return -EFAULT;

	uids[count] = '\0';
	end_uid = uids;
	start_uid = strsep(&end_uid, "-");

	if (!start_uid || !end_uid)
		return -EINVAL;

	if (kstrtol(start_uid, 10, &uid_start) != 0 ||
		kstrtol(end_uid, 10, &uid_end) != 0) {
		return -EINVAL;
	}

	for (; uid_start <= uid_end; uid_start++) {
		struct uid_entry *uid_entry;
		struct hlist_node *tmp;
		u32 bkt = uid_to_bkt((uid_t)uid_start);

		lock_uid(uid_start);
		for_each_uid_entry_safe(uid_entry, tmp, bkt) {
			if (uid_start == uid_entry->uid) {
				hash_del_rcu(&uid_entry->hash);
				kfree_rcu(uid_entry, rcu);
			}
		}
		unlock_uid(uid_start);
	}

	return count;
}

static const struct proc_ops uid_remove_fops = {
	.proc_open	= uid_remove_open,
	.proc_release	= single_release,
	.proc_write	= uid_remove_write,
};

static void __add_uid_io_stats(struct uid_entry *uid_entry,
			struct task_io_accounting *ioac, int slot)
{
	struct io_stats *io_slot = &uid_entry->io[slot];

	io_slot->read_bytes += ioac->read_bytes;
	io_slot->write_bytes += compute_write_bytes(ioac);
	io_slot->rchar += ioac->rchar;
	io_slot->wchar += ioac->wchar;
	io_slot->fsync += ioac->syscfs;
}

static void add_uid_io_stats(struct uid_entry *uid_entry,
			struct task_struct *task, int slot)
{
	struct task_entry *task_entry __maybe_unused;

	/* avoid double accounting of dying threads */
	if (slot != UID_STATE_DEAD_TASKS && (task->flags & PF_EXITING))
		return;

	__add_uid_io_stats(uid_entry, &task->ioac, slot);
}

static void collect_task_io_stats(struct io_stats *io, struct task_struct *t)
{
	/*
	 * Tasks with PF_EXITING set are skipped and accounted via DEAD_TASKS
	 * when their exit runs. If a commit lands in between, the clamped
	 * negative delta may count such a task twice, as before this change.
	 */
	if (!(READ_ONCE(t->flags) & PF_EXITING)) {
		io->read_bytes += READ_ONCE(t->ioac.read_bytes);
		io->write_bytes += compute_write_bytes(&t->ioac);
		io->rchar += READ_ONCE(t->ioac.rchar);
		io->wchar += READ_ONCE(t->ioac.wchar);
		io->fsync += READ_ONCE(t->ioac.syscfs);
	}
}

static void collect_uid_io_stats(uid_t target_uid, struct io_stats *io)
{
	struct user_namespace *user_ns = current_user_ns();
	struct task_struct *p, *t;

	memset(io, 0, sizeof(*io));

	rcu_read_lock();
	for_each_process(p) {
		if (from_kuid_munged(user_ns, task_uid(p)) != target_uid)
			continue;

		for_each_thread(p, t)
			collect_task_io_stats(io, t);
	}
	rcu_read_unlock();
}

static void commit_uid_io(struct uid_entry *e, struct io_stats *io)
{
	compute_io_bucket_stats(&e->io[e->state], io,
				&e->io[UID_STATE_TOTAL_LAST],
				&e->io[UID_STATE_DEAD_TASKS]);
	e->io_gen++;
}

/* Task walks per refresh before committing despite a racing task exit. */
#define UID_IO_MAX_TRIES	2

/*
 * Refresh @uid's I/O stats with the task walk outside uid_lock. With
 * @new_state >= 0 (/proc/uid_procstat/set), register @uid if needed and
 * switch its state. Otherwise refresh it for uid_io_show(), which holds
 * uid_io_lock.
 */
static int update_uid_io_stats(uid_t uid, int new_state)
{
	struct uid_entry *uid_entry;
	struct io_stats io;
	bool commit = true;
	int tries;

	if (new_state < 0) {
		lockdep_assert_held(&uid_io_lock);
	} else {
		bool same;

		/* Skip the drain and the walk if the state does not change. */
		lock_uid(uid);
		uid_entry = find_uid_entry(uid);
		same = uid_entry && uid_entry->state == new_state;
		unlock_uid(uid);
		if (same)
			return 0;
	}

	for (tries = 1; ; tries++) {
		u32 start_exit_gen, start_io_gen;
		u64 id;

		sync_work_usw();

		lock_uid(uid);
		uid_entry = new_state >= 0 ? find_or_register_uid(uid) :
					     find_uid_entry(uid);
		if (!uid_entry)
			goto out_unlock;
		if (new_state < 0 && uid_entry->snap_state != UID_SNAP_READY)
			goto out_unlock;
		if (new_state >= 0 && uid_entry->state == new_state)
			goto out_unlock;
		id = uid_entry->id;
		start_exit_gen = uid_entry->exit_gen;
		start_io_gen = uid_entry->io_gen;
		unlock_uid(uid);

		collect_uid_io_stats(uid, &io);
		sync_work_usw();

		lock_uid(uid);
		uid_entry = new_state >= 0 ? find_or_register_uid(uid) :
					     find_uid_entry(uid);
		if (!uid_entry)
			goto out_unlock;
		if (new_state < 0 && uid_entry->id != id)
			goto out_unlock;
		if (new_state >= 0 && uid_entry->state == new_state)
			goto out_unlock;

		if (likely(uid_entry->id == id &&
			   uid_entry->io_gen == start_io_gen)) {
			/*
			 * No concurrent commit or re-registration. If only a
			 * task exit raced with the walk, retry once, then
			 * commit anyway, as the old walk under uid_lock did:
			 * any error is bounded by tasks exiting during the
			 * walk.
			 */
			if (likely(uid_entry->exit_gen == start_exit_gen) ||
			    tries >= UID_IO_MAX_TRIES)
				break;
		} else if (new_state < 0) {
			/*
			 * Another commit already refreshed this UID after our
			 * walk started; keep its newer stats instead of
			 * rewinding io_last with stale @io.
			 */
			commit = false;
			break;
		} else if (tries >= UID_IO_MAX_TRIES) {
			/*
			 * Never commit stale @io across a concurrent commit or
			 * UID re-registration; skip the commit and avoid
			 * rewinding io_last.
			 */
			commit = false;
			break;
		}

		unlock_uid(uid);
		cond_resched();
	}

	if (commit)
		commit_uid_io(uid_entry, &io);

	if (new_state >= 0)
		uid_entry->state = new_state;
	else
		uid_entry->snap_state = UID_SNAP_COMMITTED;
out_unlock:
	unlock_uid(uid);
	return (new_state >= 0 && !uid_entry) ? -EINVAL : 0;
}

static int uid_io_show(struct seq_file *m, void *v)
{
	struct user_namespace *user_ns = current_user_ns();
	struct uid_entry *uid_entry;
	struct task_struct *p, *t;
	u32 bkt;

	if (mutex_lock_killable(&uid_io_lock))
		return -ERESTARTSYS;
	sync_work_usw();

	for_each_bkt(bkt) {
		lock_uid_by_bkt(bkt);
		for_each_uid_entry(uid_entry, bkt) {
			uid_entry->snap_exit_gen = uid_entry->exit_gen;
			uid_entry->snap_io_gen = uid_entry->io_gen;
			uid_entry->snap_state = UID_SNAP_READY;
			memset(&uid_entry->io_curr, 0,
			       sizeof(uid_entry->io_curr));
		}
		unlock_uid_by_bkt(bkt);
	}

	rcu_read_lock();
	for_each_process(p) {
		uid_t uid = from_kuid_munged(user_ns, task_uid(p));

		uid_entry = find_uid_entry_rcu(uid);
		if (!uid_entry || uid_entry->snap_state != UID_SNAP_READY)
			continue;

		for_each_thread(p, t)
			collect_task_io_stats(&uid_entry->io_curr, t);
	}
	rcu_read_unlock();

	sync_work_usw();

	for_each_bkt(bkt) {
		if (seq_has_overflowed(m))
			break;
rescan_bkt:
		lock_uid_by_bkt(bkt);
		for_each_uid_entry(uid_entry, bkt) {
			if (uid_entry->snap_state == UID_SNAP_NONE ||
			    uid_entry->snap_state == UID_SNAP_EMITTED)
				continue;
			if (likely(uid_entry->snap_state == UID_SNAP_READY &&
				   uid_entry->exit_gen == uid_entry->snap_exit_gen &&
				   uid_entry->io_gen == uid_entry->snap_io_gen)) {
				commit_uid_io(uid_entry, &uid_entry->io_curr);
			} else if (uid_entry->snap_state != UID_SNAP_COMMITTED) {
				uid_t uid = uid_entry->uid;

				unlock_uid_by_bkt(bkt);
				update_uid_io_stats(uid, -1);
				goto rescan_bkt;
			}
			uid_entry->snap_state = UID_SNAP_EMITTED;

			seq_printf(m, "%d %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
				uid_entry->uid,
				uid_entry->io[UID_STATE_FOREGROUND].rchar,
				uid_entry->io[UID_STATE_FOREGROUND].wchar,
				uid_entry->io[UID_STATE_FOREGROUND].read_bytes,
				uid_entry->io[UID_STATE_FOREGROUND].write_bytes,
				uid_entry->io[UID_STATE_BACKGROUND].rchar,
				uid_entry->io[UID_STATE_BACKGROUND].wchar,
				uid_entry->io[UID_STATE_BACKGROUND].read_bytes,
				uid_entry->io[UID_STATE_BACKGROUND].write_bytes,
				uid_entry->io[UID_STATE_FOREGROUND].fsync,
				uid_entry->io[UID_STATE_BACKGROUND].fsync);
			if (seq_has_overflowed(m))
				break;
		}
		unlock_uid_by_bkt(bkt);
	}

	if (!seq_has_overflowed(m))
		WRITE_ONCE(uid_io_size_hint, m->count);
	mutex_unlock(&uid_io_lock);
	return 0;
}

static int uid_io_open(struct inode *inode, struct file *file)
{
	return single_open_size(file, uid_io_show, pde_data(inode),
				READ_ONCE(uid_io_size_hint) + SZ_4K);
}

static const struct proc_ops uid_io_fops = {
	.proc_open	= uid_io_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int uid_procstat_open(struct inode *inode, struct file *file)
{
	return single_open(file, NULL, NULL);
}

static ssize_t uid_procstat_write(struct file *file,
			const char __user *buffer, size_t count, loff_t *ppos)
{
	char input[128];
	int argc, state;
	uid_t uid;

	if (count >= sizeof(input))
		return -EINVAL;

	if (copy_from_user(input, buffer, count))
		return -EFAULT;

	input[count] = '\0';

	argc = sscanf(input, "%u %d", &uid, &state);
	if (argc != 2)
		return -EINVAL;

	if (state != UID_STATE_BACKGROUND && state != UID_STATE_FOREGROUND)
		return -EINVAL;

	return update_uid_io_stats(uid, state) ?: count;
}

static const struct proc_ops uid_procstat_fops = {
	.proc_open	= uid_procstat_open,
	.proc_release	= single_release,
	.proc_write	= uid_procstat_write,
};

struct update_stats_work {
	uid_t uid;
	struct task_io_accounting ioac;
	u64 utime;
	u64 stime;
	struct llist_node node;

	ANDROID_OEM_DATA(1);
};

static LLIST_HEAD(work_usw);

/*
 * Apply exits deferred to work_usw, waiting for any drain in flight.
 *
 * The xchg() in llist_del_all() is a full barrier, ordering a caller's
 * preceding task walk before the drain. An exiting task is queued by
 * llist_add() before release_task() unhashes it, so a task such a walk
 * missed because it was already unhashed is applied here. Exits applied
 * directly under uid_lock bump exit_gen instead.
 */
static void sync_work_usw(void)
{
	struct update_stats_work *usw, *t;
	struct uid_entry *uid_entry;
	struct task_entry *task_entry __maybe_unused;
	struct llist_node *node;

	mutex_lock(&usw_lock);
	node = llist_del_all(&work_usw);
	llist_for_each_entry_safe(usw, t, node, node) {
		lock_uid(usw->uid);
		uid_entry = find_uid_entry(usw->uid);
		if (!uid_entry)
			goto next;

		uid_entry->utime += usw->utime;
		uid_entry->stime += usw->stime;
		uid_entry->exit_gen++;
		UPDATE_ANDROID_OEM_DATA(OEM_DATA_PTR(uid_entry),
					OEM_DATA_PTR(usw), NULL, 0);

		__add_uid_io_stats(uid_entry, &usw->ioac, UID_STATE_DEAD_TASKS);
next:
		unlock_uid(usw->uid);
		kfree(usw);
	}
	mutex_unlock(&usw_lock);
}

static void update_stats_workfn(struct work_struct *work)
{
	sync_work_usw();
}
static DECLARE_WORK(update_stats_work, update_stats_workfn);

static void uid_process_exit(void *data, struct task_struct *task)
{
	struct uid_entry *uid_entry;
	u64 utime, stime;
	uid_t uid;

	if (!task)
		return;

	uid = from_kuid_munged(current_user_ns(), task_uid(task));
	if (!trylock_uid(uid)) {
		struct update_stats_work *usw;

		/* Tracepoint probes run with preemption disabled here. */
		usw = kmalloc(sizeof(*usw), GFP_NOWAIT);
		if (usw) {
			usw->uid = uid;
			/*
			 * Copy task->ioac since task might be destroyed before
			 * the work is later performed.
			 */
			usw->ioac = task->ioac;
			task_cputime_adjusted(task, &usw->utime, &usw->stime);
#ifdef CONFIG_ANDROID_VENDOR_OEM_DATA
			usw->android_oem_data1 = 0;
#endif
			UPDATE_ANDROID_OEM_DATA(NULL, OEM_DATA_PTR(usw), task, 1);
			llist_add(&usw->node, &work_usw);
			schedule_work(&update_stats_work);
		}
		return;
	}

	uid_entry = find_or_register_uid(uid);
	if (!uid_entry) {
		pr_err("%s: failed to find uid %d\n", __func__, uid);
		goto exit;
	}

	task_cputime_adjusted(task, &utime, &stime);
	uid_entry->utime += utime;
	uid_entry->stime += stime;
	uid_entry->exit_gen++;
	UPDATE_ANDROID_OEM_DATA(OEM_DATA_PTR(uid_entry), NULL, task, 2);

	add_uid_io_stats(uid_entry, task, UID_STATE_DEAD_TASKS);

exit:
	unlock_uid(uid);
}

static int __init proc_uid_sys_stats_init(void)
{
	init_hash_table_and_lock();

	cpu_parent = proc_mkdir("uid_cputime", NULL);
	if (!cpu_parent) {
		pr_err("%s: failed to create uid_cputime proc entry\n",
			__func__);
		goto err;
	}

	proc_create_data("remove_uid_range", 0222, cpu_parent,
		&uid_remove_fops, NULL);
	proc_create_data("show_uid_stat", 0444, cpu_parent,
		&uid_cputime_fops, NULL);

	io_parent = proc_mkdir("uid_io", NULL);
	if (!io_parent) {
		pr_err("%s: failed to create uid_io proc entry\n",
			__func__);
		goto err;
	}

	proc_create_data("stats", 0444, io_parent,
		&uid_io_fops, NULL);

	proc_parent = proc_mkdir("uid_procstat", NULL);
	if (!proc_parent) {
		pr_err("%s: failed to create uid_procstat proc entry\n",
			__func__);
		goto err;
	}

	proc_create_data("set", 0222, proc_parent,
		&uid_procstat_fops, NULL);

	register_trace_sched_process_exit(uid_process_exit, NULL);

	return 0;

err:
	remove_proc_subtree("uid_cputime", NULL);
	remove_proc_subtree("uid_io", NULL);
	remove_proc_subtree("uid_procstat", NULL);
	return -ENOMEM;
}

early_initcall(proc_uid_sys_stats_init);
