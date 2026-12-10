// SPDX-License-Identifier: GPL-2.0
/*
 * wake_mon: que saca a cada CPU del reposo (idle). Solo observa.
 * Al salir de idle: la primera IRQ = causa, la primera tarea que corre = quien despierta.
 * Uso: echo 0 > /proc/wake_mon al apagar pantalla (resetea); cat al encender.
 */
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/sched.h>
#include <linux/interrupt.h>
#include <linux/ktime.h>
#include <linux/hash.h>
#include <linux/percpu.h>
#include <trace/events/sched.h>
#include <trace/events/power.h>
#include <trace/events/irq.h>

#define TBITS	10		/* 1024 procesos distintos */
#define PROBE	8		/* huecos a probar si hay choque de hash */
#define NIRQ	1024

struct tslot { pid_t tgid; char comm[TASK_COMM_LEN]; u64 n; };
struct islot { atomic64_t n; char name[16]; };

static struct tslot tasks[1 << TBITS];
static struct islot irqs[NIRQ];
static atomic64_t idle_exits, dropped, irq_other;
static u64 since_ns;
static DEFINE_RAW_SPINLOCK(lock);
static DEFINE_PER_CPU(bool, need_irq);
static DEFINE_PER_CPU(bool, need_task);

static void on_idle(void *data, unsigned int state, unsigned int cpu)
{
	if (state != PWR_EVENT_EXIT || cpu >= nr_cpu_ids)
		return;
	per_cpu(need_irq, cpu) = true;
	per_cpu(need_task, cpu) = true;
	atomic64_inc(&idle_exits);
}

static void on_irq(void *data, int irq, struct irqaction *action)
{
	struct islot *s;

	if (!this_cpu_read(need_irq))
		return;
	this_cpu_write(need_irq, false);
	if (irq < 0 || irq >= NIRQ) {
		atomic64_inc(&irq_other);
		return;
	}
	s = &irqs[irq];
	if (!s->name[0] && action && action->name)
		strscpy(s->name, action->name, sizeof(s->name));
	atomic64_inc(&s->n);
}

/* Corre con el rq lock tomado: nada que duerma, solo raw spinlock. */
static void on_switch(void *data, bool preempt, struct task_struct *prev,
		      struct task_struct *next)
{
	unsigned int i, h;
	struct tslot *s;
	pid_t tgid;

	if (!is_idle_task(prev) || !this_cpu_read(need_task))
		return;
	this_cpu_write(need_task, false);
	this_cpu_write(need_irq, false);	/* IRQ no trazada: no culpar a la siguiente */
	if (is_idle_task(next))
		return;

	tgid = next->tgid;
	h = hash_32(tgid, TBITS);
	raw_spin_lock(&lock);
	for (i = 0; i < PROBE; i++) {
		s = &tasks[(h + i) & ((1 << TBITS) - 1)];
		if (s->tgid == tgid)
			break;
		if (!s->tgid) {
			s->tgid = tgid;
			memcpy(s->comm, next->group_leader->comm, TASK_COMM_LEN);
			break;
		}
	}
	if (i < PROBE)
		s->n++;
	else
		atomic64_inc(&dropped);
	raw_spin_unlock(&lock);
}

static int show(struct seq_file *m, void *v)
{
	unsigned long flags;
	unsigned int i;

	seq_printf(m, "segundos %llu salidas_idle %lld irq_fuera_rango %lld procesos_perdidos %lld\n",
		   (ktime_get_boottime_ns() - since_ns) / NSEC_PER_SEC,
		   atomic64_read(&idle_exits), atomic64_read(&irq_other),
		   atomic64_read(&dropped));
	seq_puts(m, "# tarea: despertares tgid comm\n");
	raw_spin_lock_irqsave(&lock, flags);
	for (i = 0; i < ARRAY_SIZE(tasks); i++)
		if (tasks[i].n)
			seq_printf(m, "T %llu %d %s\n", tasks[i].n, tasks[i].tgid, tasks[i].comm);
	raw_spin_unlock_irqrestore(&lock, flags);
	seq_puts(m, "# irq: despertares irq nombre\n");
	for (i = 0; i < NIRQ; i++)
		if (atomic64_read(&irqs[i].n))
			seq_printf(m, "I %lld %u %s\n", atomic64_read(&irqs[i].n), i, irqs[i].name);
	return 0;
}

static ssize_t reset(struct file *f, const char __user *buf, size_t len, loff_t *off)
{
	unsigned long flags;
	unsigned int i;

	raw_spin_lock_irqsave(&lock, flags);
	memset(tasks, 0, sizeof(tasks));
	raw_spin_unlock_irqrestore(&lock, flags);
	for (i = 0; i < NIRQ; i++)
		atomic64_set(&irqs[i].n, 0);
	atomic64_set(&idle_exits, 0);
	atomic64_set(&dropped, 0);
	atomic64_set(&irq_other, 0);
	since_ns = ktime_get_boottime_ns();	/* boottime: cuenta tambien el suspend */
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

static void unregister_all(void)
{
	unregister_trace_sched_switch(on_switch, NULL);
	unregister_trace_irq_handler_entry(on_irq, NULL);
	unregister_trace_cpu_idle(on_idle, NULL);
	tracepoint_synchronize_unregister();
}

static int __init wake_mon_init(void)
{
	int ret;

	since_ns = ktime_get_boottime_ns();
	ret = register_trace_cpu_idle(on_idle, NULL);
	if (!ret)
		ret = register_trace_irq_handler_entry(on_irq, NULL);
	if (!ret)
		ret = register_trace_sched_switch(on_switch, NULL);
	if (!ret && !proc_create("wake_mon", 0644, NULL, &ops))
		ret = -ENOMEM;
	if (ret)
		unregister_all();	/* quitar un probe no registrado da -ENOENT, sin efecto */
	return ret;
}

static void __exit wake_mon_exit(void)
{
	remove_proc_entry("wake_mon", NULL);
	unregister_all();
}

module_init(wake_mon_init);
module_exit(wake_mon_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Quien despierta a los CPUs del idle (solo lectura)");
