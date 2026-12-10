// SPDX-License-Identifier: GPL-2.0
/*
 * binder_lat: mide cuanto tarda una transaccion binder desde que se envia
 * hasta que el hilo destino la recibe. Solo observa: no cambia binder.
 * Lee /proc/binder_lat. Se quita con rmmod.
 */
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/ktime.h>
#include <linux/sched.h>
#include <linux/hash.h>
#include <linux/log2.h>
#include <trace/hooks/binder.h>

#define SLOT_BITS	10	/* 1024 transacciones en vuelo a la vez */
#define NBUCKET		24	/* buckets log2 en us: 0us .. ~8s */
#define NOUT		32	/* ultimos outliers guardados */

static unsigned int thresh_ms = 20;
module_param(thresh_ms, uint, 0644);

struct slot { const void *t; u64 ts; pid_t from; };
struct outlier { u64 ns; pid_t from, to; char comm[TASK_COMM_LEN]; bool reply; };

static struct slot slots[1 << SLOT_BITS];
static struct outlier outs[NOUT];
static unsigned int out_pos;
static u64 hist[2][NBUCKET];	/* [0]=peticion, [1]=respuesta */
static u64 overwritten;
static DEFINE_SPINLOCK(lock);

static unsigned int bucket(u64 us)
{
	return us ? min_t(unsigned int, ilog2(us) + 1, NBUCKET - 1) : 0;
}

/* Lado emisor: current = hilo que envia. Solo usamos la direccion de t como llave. */
static void on_init(void *data, struct binder_transaction *t)
{
	struct slot *s = &slots[hash_ptr(t, SLOT_BITS)];

	spin_lock(&lock);
	if (s->t)
		overwritten++;
	s->t = t;
	s->ts = ktime_get_ns();
	s->from = current->tgid;
	spin_unlock(&lock);
}

/* Lado receptor: current = hilo binder del proceso destino. */
static void on_received(void *data, struct binder_transaction *t,
			struct binder_proc *proc, struct binder_thread *thread,
			uint32_t cmd)
{
	struct slot *s = &slots[hash_ptr(t, SLOT_BITS)];
	bool reply = cmd == BR_REPLY;
	struct outlier *o;
	u64 ns;

	if (!reply && cmd != BR_TRANSACTION && cmd != BR_TRANSACTION_SEC_CTX)
		return;

	spin_lock(&lock);
	if (s->t != t) {	/* pisada por otra transaccion: no medible */
		spin_unlock(&lock);
		return;
	}
	ns = ktime_get_ns() - s->ts;
	s->t = NULL;
	hist[reply][bucket(ns / NSEC_PER_USEC)]++;
	if (ns >= (u64)READ_ONCE(thresh_ms) * NSEC_PER_MSEC) {
		o = &outs[out_pos++ % NOUT];
		o->ns = ns;
		o->from = s->from;
		o->to = current->tgid;
		o->reply = reply;
		get_task_comm(o->comm, current);
	}
	spin_unlock(&lock);
}

static int show(struct seq_file *m, void *v)
{
	unsigned int i, n;

	spin_lock(&lock);
	seq_printf(m, "thresh_ms %u overwritten %llu\n", thresh_ms, overwritten);
	seq_puts(m, "# <us\tpeticion\trespuesta\n");
	for (i = 0; i < NBUCKET; i++)
		if (hist[0][i] || hist[1][i])
			seq_printf(m, "%llu\t%llu\t%llu\n",
				   i ? 1ULL << i : 1ULL, hist[0][i], hist[1][i]);
	seq_puts(m, "# outliers: ms from_tgid to_tgid to_comm tipo\n");
	n = min_t(unsigned int, out_pos, NOUT);
	for (i = 0; i < n; i++) {
		struct outlier *o = &outs[(out_pos - n + i) % NOUT];

		seq_printf(m, "%llu.%03llu %d %d %s %s\n",
			   o->ns / NSEC_PER_MSEC, (o->ns / NSEC_PER_USEC) % 1000,
			   o->from, o->to, o->comm, o->reply ? "reply" : "tx");
	}
	spin_unlock(&lock);
	return 0;
}

static int __init binder_lat_init(void)
{
	int ret;

	ret = register_trace_android_vh_binder_transaction_init(on_init, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_vh_binder_transaction_received(on_received, NULL);
	if (ret)
		goto err_init;
	if (!proc_create_single("binder_lat", 0444, NULL, show)) {
		ret = -ENOMEM;
		goto err_recv;
	}
	return 0;

err_recv:
	unregister_trace_android_vh_binder_transaction_received(on_received, NULL);
err_init:
	unregister_trace_android_vh_binder_transaction_init(on_init, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

static void __exit binder_lat_exit(void)
{
	remove_proc_entry("binder_lat", NULL);
	unregister_trace_android_vh_binder_transaction_received(on_received, NULL);
	unregister_trace_android_vh_binder_transaction_init(on_init, NULL);
	/* espera a que ningun CPU siga dentro de on_* antes de liberar el codigo */
	tracepoint_synchronize_unregister();
}

module_init(binder_lat_init);
module_exit(binder_lat_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Histograma de latencia binder (solo lectura)");
