// SPDX-License-Identifier: GPL-2.0
/*
 * binder_frozen: cuenta transacciones binder hacia procesos congelados
 * (freezer cgroup o PF_FROZEN). Solo observa.
 * Ve: async encoladas a apps congeladas, y sync a apps congeladas por cgroup
 * sin BINDER_FREEZE (el emisor queda esperando). Las sync a procesos con
 * BINDER_FREEZE se rechazan antes del hook y no se ven aqui.
 * El hook no dice si es sync o async: se cuentan juntas.
 * Uso: cat /proc/binder_frozen ; echo 0 > /proc/binder_frozen resetea.
 */
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/sched.h>
#include <linux/cgroup.h>
#include <linux/freezer.h>
#include <linux/hash.h>
#include <trace/hooks/binder.h>

#define PBITS	9	/* 512 pares emisor->destino */
#define PROBE	8

struct pair {
	pid_t from, to;
	char from_comm[TASK_COMM_LEN], to_comm[TASK_COMM_LEN];
	u64 n;
};

static struct pair pairs[1 << PBITS];
static u64 dropped;
static DEFINE_RAW_SPINLOCK(lock);

/* Llamado con el inner lock de binder tomado: no dormir. */
static void on_tx(void *data, struct task_struct *caller, struct task_struct *target,
		  struct task_struct *th, int node_debug_id, unsigned int code,
		  bool pending_async)
{
	unsigned int i, h;
	struct pair *p;

	if (!target || !(cgroup_task_frozen(target) || frozen(target)))
		return;
	h = hash_32((u32)caller->tgid * 31 + target->tgid, PBITS);
	raw_spin_lock(&lock);
	for (i = 0; i < PROBE; i++) {
		p = &pairs[(h + i) & ((1 << PBITS) - 1)];
		if (p->from == caller->tgid && p->to == target->tgid)
			break;
		if (!p->from) {
			p->from = caller->tgid;
			p->to = target->tgid;
			memcpy(p->from_comm, caller->group_leader->comm, TASK_COMM_LEN);
			memcpy(p->to_comm, target->comm, TASK_COMM_LEN);
			break;
		}
	}
	if (i == PROBE)
		dropped++;
	else
		p->n++;
	raw_spin_unlock(&lock);
}

static int show(struct seq_file *m, void *v)
{
	unsigned long flags;
	unsigned int i;

	raw_spin_lock_irqsave(&lock, flags);
	seq_printf(m, "pares_perdidos %llu\n# n from_tgid from_comm -> to_tgid to_comm\n", dropped);
	for (i = 0; i < ARRAY_SIZE(pairs); i++)
		if (pairs[i].from)
			seq_printf(m, "%llu %d %s -> %d %s\n", pairs[i].n,
				   pairs[i].from, pairs[i].from_comm, pairs[i].to, pairs[i].to_comm);
	raw_spin_unlock_irqrestore(&lock, flags);
	return 0;
}

static ssize_t reset(struct file *f, const char __user *buf, size_t len, loff_t *off)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&lock, flags);
	memset(pairs, 0, sizeof(pairs));
	dropped = 0;
	raw_spin_unlock_irqrestore(&lock, flags);
	return len;
}

static int open(struct inode *inode, struct file *file)
{
	return single_open(file, show, NULL);
}

static const struct proc_ops ops = {
	.proc_open	= open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
	.proc_write	= reset,
};

static int __init binder_frozen_init(void)
{
	int ret = register_trace_android_vh_binder_proc_transaction(on_tx, NULL);

	if (ret)
		return ret;
	if (!proc_create("binder_frozen", 0644, NULL, &ops)) {
		unregister_trace_android_vh_binder_proc_transaction(on_tx, NULL);
		tracepoint_synchronize_unregister();
		return -ENOMEM;
	}
	return 0;
}

static void __exit binder_frozen_exit(void)
{
	remove_proc_entry("binder_frozen", NULL);
	unregister_trace_android_vh_binder_proc_transaction(on_tx, NULL);
	tracepoint_synchronize_unregister();
}

module_init(binder_frozen_init);
module_exit(binder_frozen_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Transacciones binder hacia procesos congelados (solo lectura)");
