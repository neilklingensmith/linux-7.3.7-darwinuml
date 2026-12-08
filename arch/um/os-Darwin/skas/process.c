// SPDX-License-Identifier: GPL-2.0
/*
 * UML processes on macOS, and the kernel's own thread switching.
 *
 * Each UML address space (mm) runs in a stub host process: this program
 * started again in stub mode (um_stub_main), emptied, and from then on
 * driven entirely through Mach: the kernel holds the stub's task and
 * thread ports, changes its address space with mach_vm_* calls
 * (skas/mem.c), and receives its system calls and faults as exception
 * messages on a port of its own.
 *
 *   - System calls: every "svc" in the process's code is rewritten into
 *     "brk #UM_BRK_SYSCALL" (skas/mem.c), which raises EXC_BREAKPOINT.
 *     The exception message carries the registers; the reply carries the
 *     registers to resume with.  Between the two the stub waits, parked.
 *   - Faults arrive as EXC_BAD_ACCESS, with the address and the access
 *     type (the ESR) in the thread's exception state.
 *   - Preemption: the timer interrupt sends the waiting kernel a message
 *     on the same port (um_stub_alarm); the kernel suspends the stub,
 *     takes its registers and parks it on a brk in the stub code page.
 *     thread_suspend() does not wait for the thread to stop, and a
 *     runnable thread may not yet have taken our last reply, so the
 *     kernel waits for it to stop before reading its registers.
 *   - TLS: the process's tpidr_el0 becomes tpidrro_el0, which only XNU
 *     can set (thread_set_tsd_base); the stub runs a short trampoline for
 *     it whenever the value changes.  The trampoline page is made
 *     executable only while it runs, as it holds a real (Darwin) svc.
 *
 *   - x18: Linux code uses it as an ordinary register, but Darwin
 *     reserves it and zeroes it on every return to user mode.  The stub
 *     thread switches to the "custom x18 ABI" (macOS 26.4), under which
 *     XNU keeps it like any other register.  That needs the
 *     com.apple.security.custom-x18-abi-toggle entitlement, which is
 *     granted at exec time: hence stubs are spawned, not forked.
 *
 *   - Emptying a stub keeps one host region: libmalloc's deferred-
 *     reclamation ring, which the kernel reads whenever it likes and
 *     kills the process (a guard exception) if it cannot.  The stub
 *     flushes the ring first, so it names no memory that goes away.
 *
 *   - Threads: a stub has a host thread per CPU that has run the process
 *     (struct um_sthread), each with its own exception port, used by that
 *     CPU alone; so under SMP threads of one process run on several CPUs
 *     at once, and no CPU waits for another to leave the stub (the
 *     turnstile other UML hosts use).  The first thread is the spawned
 *     one; the others are created in the stub and switch themselves to
 *     the custom x18 ABI (STUB_THREAD_START).
 *
 * A stub only ever waits in an exception (never just suspended).  If the
 * kernel process dies, the exception has no handler and becomes a
 * synchronous signal, which the stub leaves at its default (fatal)
 * action: stubs die with the kernel.
 *
 * Thread switching (setjmp/longjmp between kernel stacks) is the same as
 * on Linux.
 */
#include <stdlib.h>
#include <stdbool.h>
#include <stddef.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <signal.h>
#include <pthread.h>
#include <sys/wait.h>
#include <limits.h>
#include <spawn.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <os/arch/arm64.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/notify.h>
#include <as-layout.h>
#include <init.h>
#include <kern_util.h>
#include <mem.h>
#include <os.h>
#include <registers.h>
#include <skas.h>
#include <smp.h>
#include <mm_id.h>
#include <longjmp.h>
#include <sysdep/ptrace.h>
#include <sysdep/ptrace_user.h>
#include <sysdep/stub.h>
#include "../internal.h"
#include "darwin_skas.h"

int using_seccomp;
static int unscheduled_userspace_iterations;

int is_skas_winch(int pid, int fd, void *data)
{
	return pid == getpgrp();
}

/* Linux signal numbers and si_codes the kernel is handed */
#define L_SIGILL	4
#define L_SIGTRAP	5
#define L_SIGBUS	7
#define L_SIGFPE	8
#define L_ILL_ILLOPC	1
#define L_TRAP_BRKPT	1
#define L_BUS_ADRALN	1
#define L_FPE_FLTINV	7

/* The stub pages: code at STUB_CODE, the TLS trampoline at STUB_DATA */
#define STUB_PARK		(STUB_CODE + 0x10)
#define STUB_THREAD_START	(STUB_CODE + 0x20)
#define STUB_THREAD_STARTED	(STUB_THREAD_START + 3 * 4)
#define STUB_TLS_TRAMP		STUB_DATA
#define STUB_TLS_TRAMP_END	(STUB_TLS_TRAMP + 3 * 4)

#define UM_EXC_MASK (EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION | \
		     EXC_MASK_ARITHMETIC | EXC_MASK_BREAKPOINT)

#define UM_WAKE_ID 0x554d4c57	/* "UMLW": um_stub_alarm's message */

#pragma pack(push, 4)
struct exc_request {	/* mach_exception_raise_state_identity */
	mach_msg_header_t head;
	mach_msg_body_t body;
	mach_msg_port_descriptor_t thread;
	mach_msg_port_descriptor_t task;
	NDR_record_t ndr;
	exception_type_t exception;
	mach_msg_type_number_t code_count;
	int64_t code[2];
	int flavor;
	mach_msg_type_number_t state_count;
	natural_t state[1296];
	mach_msg_trailer_t trailer;
};

struct exc_reply {
	mach_msg_header_t head;
	NDR_record_t ndr;
	kern_return_t ret;
	int flavor;
	mach_msg_type_number_t state_count;
	natural_t state[ARM_THREAD_STATE64_COUNT];
};
#pragma pack(pop)

#define EXC_REQUEST_ID 2407	/* mach_exc subsystem: raise_state_identity */

/*
 * Per CPU: each CPU waits on the port of its own thread in the stub it
 * runs (struct um_sthread).  Indexed by um_this_cpu() at every use, never
 * __thread (see there).
 */
static struct skas_cpu {
	union {
		mach_msg_header_t head;
		struct exc_request exc;
		mach_dead_name_notification_t dead;
		char buf[sizeof(struct exc_request) + 64];
	} rcv;

	/* what the last exception said */
	struct {
		exception_type_t type;
		int64_t code[2];
		arm_thread_state64_t state;
	} last;

	/* the stub thread this CPU waits for in stub_run(), for um_stub_alarm() */
	struct um_sthread *volatile waiting_stub;
} skas_cpu[CONFIG_NR_CPUS];

#define this_rcv	(skas_cpu[um_this_cpu()].rcv)
#define this_last	(skas_cpu[um_this_cpu()].last)
#define this_waiting	(skas_cpu[um_this_cpu()].waiting_stub)

/*
 * All stubs, for um_stub_kill(); stubs_lock (a host mutex) is taken with
 * interrupts off, so that no interrupt handler on this CPU can find it held.
 */
static struct um_stub *stubs;
static pthread_mutex_t stubs_lock = PTHREAD_MUTEX_INITIALIZER;

static int stubs_lock_irqsave(void)
{
	int flags = um_set_signals(0);

	pthread_mutex_lock(&stubs_lock);
	return flags;
}

static void stubs_unlock_irqrestore(int flags)
{
	pthread_mutex_unlock(&stubs_lock);
	um_set_signals(flags);
}

enum { RECV_TIMEOUT, RECV_EXC, RECV_WAKE, RECV_DEAD };

/* debugging: a stub thread's recent history, printed on an anomaly */
enum { H_REPLY = 1, H_EXC, H_WAKE, H_SUSPEND, H_SETPARK, H_RESUME, H_TLS,
       H_RUN, H_RUNEND, H_PREEMPT_EXC };
static const char *const h_names[] = { "?", "reply", "exc", "wake",
	"suspend", "set-park", "resume", "tls", "run", "run-end",
	"preempt-exc" };
static unsigned int h_seq;

static void sth_log(struct um_sthread *t, int op, unsigned long long pc)
{
	struct um_shist *h = &t->hist[t->hpos++ % 32];

	h->op = op;
	h->cpu = um_this_cpu();
	h->pid = get_current_pid();
	h->seq = __atomic_add_fetch(&h_seq, 1, __ATOMIC_RELAXED);
	h->pc = pc;
}

static void sth_dump(struct um_sthread *t, const char *why)
{
	unsigned int i, n = t->hpos;

	printk(UM_KERN_ERR "stub %d thread for cpu %ld: %s (cpu %d, task %d, owner %d)\n",
	       t->stub->pid, (long)(t - t->stub->th), why, um_this_cpu(),
	       get_current_pid(), t->owner);
	for (i = n > 32 ? n - 32 : 0; i < n; i++) {
		struct um_shist *h = &t->hist[i % 32];

		printk(UM_KERN_ERR "  #%u %s cpu %d task %d pc 0x%llx\n", h->seq,
		       h->op < sizeof(h_names) / sizeof(h_names[0]) ?
		       h_names[h->op] : "?", h->cpu, h->pid, h->pc);
	}
}

/* Wait for the next message on the stub's port (timeout_ms < 0: forever) */
static int stub_recv(struct um_sthread *t, int timeout_ms)
{
	kern_return_t kr;

	for (;;) {
		kr = mach_msg(&this_rcv.head,
			      MACH_RCV_MSG | (timeout_ms >= 0 ? MACH_RCV_TIMEOUT : 0),
			      0, sizeof(this_rcv), t->port,
			      timeout_ms >= 0 ? timeout_ms : MACH_MSG_TIMEOUT_NONE,
			      MACH_PORT_NULL);
		if (kr == MACH_RCV_TIMED_OUT)
			return RECV_TIMEOUT;
		if (kr == MACH_RCV_INTERRUPTED)
			continue;
		if (kr != KERN_SUCCESS) {
			printk(UM_KERN_ERR "stub %d: mach_msg receive: %s\n",
			       t->stub->pid, mach_error_string(kr));
			return RECV_DEAD;
		}

		switch (this_rcv.head.msgh_id) {
		case EXC_REQUEST_ID:
			if (t->thread != MACH_PORT_NULL &&
			    this_rcv.exc.thread.name != t->thread) {
				int i, who = -1;

				for (i = 0; i < CONFIG_NR_CPUS; i++)
					if (t->stub->th[i].thread == this_rcv.exc.thread.name)
						who = i;
				printk(UM_KERN_ERR "stub %d: exception %d at 0x%llx on cpu %ld's port from cpu %d's thread\n",
				       t->stub->pid, this_rcv.exc.exception,
				       ((arm_thread_state64_t *)this_rcv.exc.state)->__pc,
				       (long)(t - t->stub->th), who);
				sth_dump(t, "foreign exception");
				if (who >= 0)
					sth_dump(&t->stub->th[who], "its thread");
			}
			/* keep one send right to each */
			if (t->stub->task == MACH_PORT_NULL)
				t->stub->task = this_rcv.exc.task.name;
			else
				mach_port_deallocate(mach_task_self(),
						     this_rcv.exc.task.name);
			if (t->thread == MACH_PORT_NULL)
				t->thread = this_rcv.exc.thread.name;
			else
				mach_port_deallocate(mach_task_self(),
						     this_rcv.exc.thread.name);
			t->reply = this_rcv.head.msgh_remote_port;
			this_last.type = this_rcv.exc.exception;
			this_last.code[0] = this_rcv.exc.code[0];
			this_last.code[1] = this_rcv.exc.code[1];
			memcpy(&this_last.state, this_rcv.exc.state, sizeof(this_last.state));
			t->exc_pc = this_last.state.__pc;
			sth_log(t, H_EXC, this_last.state.__pc);
			return RECV_EXC;
		case UM_WAKE_ID:
			sth_log(t, H_WAKE, 0);
			return RECV_WAKE;
		case MACH_NOTIFY_DEAD_NAME:
			mach_port_deallocate(mach_task_self(),
					     this_rcv.dead.not_port);
			return RECV_DEAD;
		default:
			mach_msg_destroy(&this_rcv.head);
			break;
		}
	}
}

/* Wait for an exception, ignoring wake-ups */
static int stub_recv_exc(struct um_sthread *t, int timeout_ms)
{
	int ret;

	do {
		ret = stub_recv(t, timeout_ms);
	} while (ret == RECV_WAKE);
	return ret;
}

/* Resume a parked stub with the given registers */
static int stub_reply(struct um_sthread *t, arm_thread_state64_t *st)
{
	struct exc_reply m;
	kern_return_t kr;

	memset(&m.head, 0, sizeof(m.head));
	m.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
	m.head.msgh_remote_port = t->reply;
	m.head.msgh_id = EXC_REQUEST_ID + 100;
	m.head.msgh_size = sizeof(m);
	m.ndr = NDR_record;
	m.ret = KERN_SUCCESS;
	m.flavor = ARM_THREAD_STATE64;
	m.state_count = ARM_THREAD_STATE64_COUNT;
	memcpy(m.state, st, sizeof(*st));
	sth_log(t, H_REPLY, st->__pc);
	if (t->reply == MACH_PORT_NULL)
		sth_dump(t, "reply with no exception pending");
	t->reply = MACH_PORT_NULL;
	kr = mach_msg(&m.head, MACH_SEND_MSG, sizeof(m), 0, MACH_PORT_NULL,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS) {
		printk(UM_KERN_ERR "stub %d: exception reply: %s\n", t->stub->pid,
		       mach_error_string(kr));
		return -EINVAL;
	}
	return 0;
}

static void regs_to_state(struct uml_pt_regs *regs, arm_thread_state64_t *st)
{
	int i;

	for (i = 0; i < 29; i++)
		st->__x[i] = regs->gp[HOST_X0 + i];
	st->__fp = regs->gp[HOST_FP];
	st->__lr = regs->gp[HOST_LR];
	st->__sp = regs->gp[HOST_SP];
	st->__pc = regs->gp[HOST_PC];
	st->__cpsr = regs->gp[HOST_PSTATE] & 0xf0000000;	/* NZCV */
	st->__pad = 0;
}

static void state_to_regs(arm_thread_state64_t *st, struct uml_pt_regs *regs)
{
	int i;

	for (i = 0; i < 29; i++)
		regs->gp[HOST_X0 + i] = st->__x[i];
	regs->gp[HOST_FP] = st->__fp;
	regs->gp[HOST_LR] = st->__lr;
	regs->gp[HOST_SP] = st->__sp;
	regs->gp[HOST_PC] = st->__pc;
	regs->gp[HOST_PSTATE] = st->__cpsr & 0xf0000000;
}

/* regs->fp: v0..v31, fpsr, fpcr */
/*
 * thread_get_state() and thread_set_state() wait for the thread to stop,
 * and a signal to us (the timer's, SIGIO) breaks off the wait with
 * KERN_ABORTED: try again.
 */
static kern_return_t th_get_state(thread_act_t th, thread_state_flavor_t flavor,
				  thread_state_t state,
				  mach_msg_type_number_t *cnt)
{
	mach_msg_type_number_t n = *cnt;
	kern_return_t kr;

	do {
		*cnt = n;
		kr = thread_get_state(th, flavor, state, cnt);
	} while (kr == KERN_ABORTED);
	return kr;
}

static kern_return_t th_set_state(thread_act_t th, thread_state_flavor_t flavor,
				  thread_state_t state,
				  mach_msg_type_number_t cnt)
{
	kern_return_t kr;

	do {
		kr = thread_set_state(th, flavor, state, cnt);
	} while (kr == KERN_ABORTED);
	return kr;
}

static int put_fp(struct um_sthread *t, struct uml_pt_regs *regs)
{
	arm_neon_state64_t n;

	memcpy(&n.__v, regs->fp, sizeof(n.__v));
	n.__fpsr = regs->fp[64];
	n.__fpcr = regs->fp[65];
	return th_set_state(t->thread, ARM_NEON_STATE64,
				(thread_state_t) &n, ARM_NEON_STATE64_COUNT);
}

static int get_fp(struct um_sthread *t, struct uml_pt_regs *regs)
{
	arm_neon_state64_t n;
	mach_msg_type_number_t cnt = ARM_NEON_STATE64_COUNT;
	kern_return_t kr;

	kr = th_get_state(t->thread, ARM_NEON_STATE64, (thread_state_t) &n,
			      &cnt);
	if (kr != KERN_SUCCESS)
		return kr;
	memcpy(regs->fp, &n.__v, sizeof(n.__v));
	regs->fp[64] = n.__fpsr;
	regs->fp[65] = n.__fpcr;
	return 0;
}

/* Run the TLS trampoline on a parked thread, the page executable */
static int stub_run_tls_tramp(struct um_sthread *t, unsigned long tls)
{
	arm_thread_state64_t st;

	memset(&st, 0, sizeof(st));
	st.__pc = STUB_TLS_TRAMP;
	st.__x[0] = tls;
	sth_log(t, H_TLS, tls);
	if (stub_reply(t, &st) || stub_recv_exc(t, -1) != RECV_EXC)
		return -EINVAL;
	if (this_last.type != EXC_BREAKPOINT ||
	    this_last.state.__pc != STUB_TLS_TRAMP_END) {
		printk(UM_KERN_ERR "stub %d: TLS trampoline: exception %d "
		       "(0x%llx) at 0x%llx\n", t->stub->pid, this_last.type,
		       (unsigned long long) this_last.code[0],
		       this_last.state.__pc);
		return -EINVAL;
	}

	return 0;
}

/*
 * Give a parked stub thread a new tpidrro_el0.  Other threads of the
 * process may be running the trampoline too, or user code.
 */
static int stub_set_tls(struct um_sthread *t, unsigned long tls)
{
	struct um_stub *s = t->stub;
	kern_return_t kr;
	int err;

	/* the page's protection changes only with tls_lock held */
	pthread_mutex_lock(&s->tls_lock);
	kr = KERN_SUCCESS;
	if (s->tls_users++ == 0)
		kr = mach_vm_protect(s->task, STUB_TLS_TRAMP, UM_KERN_PAGE_SIZE,
				     FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	pthread_mutex_unlock(&s->tls_lock);
	if (kr != KERN_SUCCESS)
		err = -EINVAL;
	else
		err = stub_run_tls_tramp(t, tls);

	pthread_mutex_lock(&s->tls_lock);
	if (--s->tls_users == 0)
		mach_vm_protect(s->task, STUB_TLS_TRAMP, UM_KERN_PAGE_SIZE,
				FALSE, VM_PROT_NONE);
	pthread_mutex_unlock(&s->tls_lock);
	if (!err)
		t->tls = tls;
	return err;
}

/*
 * Kernel side: preempt the process running in a stub.  Called from the
 * timer interrupt or an IPI, i.e. in signal context while this CPU's
 * thread waits in stub_run(); only a non-blocking message send is done here.
 */
static void stub_wake(struct um_sthread *t)
{
	mach_msg_header_t m;

	memset(&m, 0, sizeof(m));
	m.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	m.msgh_remote_port = t->port;
	m.msgh_id = UM_WAKE_ID;
	m.msgh_size = sizeof(m);
	/* a full queue already holds wake-ups */
	mach_msg(&m, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(m), 0,
		 MACH_PORT_NULL, 0, MACH_PORT_NULL);
}

void um_stub_alarm(int pid)
{
	struct um_sthread *t = this_waiting;

	if (t && t->stub->pid == pid)
		stub_wake(t);
}

/*
 * Kernel side, from another CPU: make CPU cpu stop the process in its
 * stub, for a TLB shootdown (um_tlb_flush_running()).  That CPU takes this
 * as a preemption, or (wake-ups before a run are dropped) sees
 * mm_id->sync_req changed before it resumes the process.  The caller saw
 * mm_id->running[cpu] set, which the CPU does after starting its thread.
 */
void os_stub_kick(struct mm_id *mm_id, int cpu)
{
	struct um_stub *s = mm_id->host;

	if (s && s->th[cpu].port)
		stub_wake(&s->th[cpu]);
}

enum { EV_DEAD, EV_SYSCALL, EV_FAULT, EV_SIGNAL, EV_PREEMPT, EV_SET_TLS,
       EV_EMULATED, EV_RESYNC };

struct stub_event {
	int sig, si_code;
	struct faultinfo fi;
};

/* The stub was stopped by a wake-up: take its registers and park it */
static int stub_preempt(struct um_sthread *t, struct uml_pt_regs *regs)
{
	arm_thread_state64_t st;
	mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
	kern_return_t kr;
	int ret, tries, slow_noted = 0;
	uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

suspend:
	sth_log(t, H_SUSPEND, 0);
	kr = thread_suspend(t->thread);
	if (kr != KERN_SUCCESS) {
		printk(UM_KERN_ERR "stub %d: thread_suspend: %s\n", t->stub->pid,
		       mach_error_string(kr));
		return RECV_DEAD;
	}

	/*
	 * thread_suspend() returns once the thread is off the CPU, not once it
	 * has stopped: one still runnable may yet have to take our last reply
	 * (whose state thread_get_state() would not show) or finish raising
	 * an exception.  Wait until it is no longer runnable, or has trapped.
	 */
	for (tries = 0; ; tries++) {
		thread_basic_info_data_t info;
		mach_msg_type_number_t icnt = THREAD_BASIC_INFO_COUNT;

		do {
			ret = stub_recv(t, 0);
		} while (ret == RECV_WAKE);
		if (ret != RECV_TIMEOUT) {
			thread_resume(t->thread);
			return ret;
		}
		kr = thread_info(t->thread, THREAD_BASIC_INFO,
				 (thread_info_t) &info, &icnt);
		if (kr != KERN_SUCCESS) {
			thread_resume(t->thread);
			return RECV_DEAD;
		}
		/* suspended threads show as waiting */
		if (info.run_state != TH_STATE_RUNNING)
			break;
		/*
		 * A busy Mac can keep a suspended thread on its way off the
		 * CPU (in a page fault, say) for a while: wait by time, not
		 * by a number of yields, before giving the process up.
		 */
		if (tries > 0 && (tries & 255) == 0) {
			uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;

			if (ns > 5000000000ULL) {
				printk(UM_KERN_ERR "stub %d: does not stop in %llu ms "
				       "(run state %d, %d tries)\n", t->stub->pid,
				       (unsigned long long) ns / 1000000,
				       info.run_state, tries);
				thread_resume(t->thread);
				return RECV_DEAD;
			}
			if (ns > 50000000ULL && !slow_noted) {
				slow_noted = 1;
				printk(UM_KERN_WARNING "stub %d: slow to stop (%llu ms so far)\n",
				       t->stub->pid, (unsigned long long) ns / 1000000);
			}
		}
		swtch_pri(0);
	}

	kr = th_get_state(t->thread, ARM_THREAD_STATE64,
			      (thread_state_t) &st, &cnt);
	if (kr == KERN_SUCCESS)
		kr = get_fp(t, regs);
	if (kr != KERN_SUCCESS) {
		printk(UM_KERN_ERR "stub %d: preempt get state: %s (%d)\n",
		       t->stub->pid, mach_error_string(kr), kr);
		thread_resume(t->thread);
		return RECV_DEAD;
	}

	/*
	 * Still where it raised the exception we last answered: it may not
	 * have taken our reply yet, and a thread that has not shows the
	 * state from before the reply (a park or the TLS trampoline's end,
	 * with their registers), not the process's.  Let it take the reply
	 * and stop it again.  (A thread that took it and came back to the
	 * same place only costs another round.)
	 */
	if (st.__pc == t->exc_pc) {
		static int noted;

		if (noted < 5) {
			noted++;
			printk(UM_KERN_INFO "stub %d: preempted before taking our reply (at 0x%llx): again\n",
			       t->stub->pid, st.__pc);
		}
		sth_log(t, H_RESUME, st.__pc);
		thread_resume(t->thread);
		if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start > 5000000000ULL) {
			printk(UM_KERN_ERR "stub %d: does not leave 0x%llx\n",
			       t->stub->pid, st.__pc);
			return RECV_DEAD;
		}
		swtch_pri(0);
		goto suspend;
	}
	state_to_regs(&st, regs);

	sth_log(t, H_SETPARK, st.__pc);
	st.__pc = STUB_PARK;
	kr = th_set_state(t->thread, ARM_THREAD_STATE64,
			      (thread_state_t) &st, ARM_THREAD_STATE64_COUNT);
	thread_resume(t->thread);
	if (kr != KERN_SUCCESS) {
		printk(UM_KERN_ERR "stub %d: preempt set state: %s (%d)\n",
		       t->stub->pid, mach_error_string(kr), kr);
		return RECV_DEAD;
	}
	if (stub_recv_exc(t, -1) != RECV_EXC)
		return RECV_DEAD;
	/*
	 * A trap it took as it was being suspended (still on its way to us
	 * when we looked above) comes first, with the state from before the
	 * park: handle it as usual.  The reply to it sets the whole state.
	 */
	if (this_last.state.__pc != STUB_PARK) {
		sth_log(t, H_PREEMPT_EXC, this_last.state.__pc);
		return RECV_EXC;
	}
	return RECV_WAKE;
}

/*
 * A system register read that macOS traps but Linux lets user space do
 * (ESR class 0x18).  macOS traps EL0 reads of CTR_EL0, the cache type
 * register, which code generators (JITs, libgcc's __clear_cache) read to
 * size their cache maintenance; Linux's arm64 kernel emulates the same read
 * when it traps.  The value is conservative: 64-byte minimum D and I cache
 * lines (Apple's are 128: smaller only means redundant cache operations),
 * and no DIC/IDC, so cache maintenance is never skipped.
 */
#define UM_CTR_EL0	0x8444c004ul

static bool emulate_mrs(uint32_t esr, struct uml_pt_regs *regs)
{
	/* ISS: Op0 [21:20] Op2 [19:17] Op1 [16:14] CRn [13:10] Rt [9:5]
	 * CRm [4:1] direction [0] (1: read) */
	uint32_t iss = esr & 0x1ffffff;
	unsigned int rt = (iss >> 5) & 31;
	const uint32_t ctr_el0 = (3 << 20) | (1 << 17) | (3 << 14) | 1;

	if ((iss & ~(31u << 5)) != ctr_el0)
		return false;
	if (rt != 31)
		regs->gp[HOST_X0 + rt] = UM_CTR_EL0;
	regs->gp[HOST_PC] += 4;
	return true;
}

/* Fill in the event for an exception the stub raised */
static int stub_exception(struct um_sthread *t, struct uml_pt_regs *regs,
			  struct stub_event *ev)
{
	arm_exception_state64_t es;
	mach_msg_type_number_t cnt = ARM_EXCEPTION_STATE64_COUNT;
	unsigned int ec, imm;

	if (th_get_state(t->thread, ARM_EXCEPTION_STATE64,
			     (thread_state_t) &es, &cnt) != KERN_SUCCESS)
		return EV_DEAD;
	ec = es.__esr >> 26;

	switch (this_last.type) {
	case EXC_BREAKPOINT:
		if (ec != 0x3c)		/* not a brk: single step, watchpoint */
			break;
		imm = es.__esr & 0xffff;
		if (imm == UM_BRK_SYSCALL) {
			regs->gp[HOST_SYSCALLNO] = regs->gp[HOST_X0 + 8];
			regs->gp[HOST_ORIG_X0] = regs->gp[HOST_X0];
			regs->gp[HOST_PC] += 4;
			return EV_SYSCALL;
		}
		if ((imm & ~31u) == UM_BRK_SET_TLS) {
			unsigned int rt = imm & 31;

			/* rt 31 is xzr */
			regs->gp[HOST_TLS] = rt == 31 ? 0 : regs->gp[HOST_X0 + rt];
			regs->gp[HOST_PC] += 4;
			return EV_SET_TLS;
		}
		break;
	case EXC_BAD_ACCESS:
		if (this_last.code[0] == EXC_ARM_DA_ALIGN ||
		    this_last.code[0] == EXC_ARM_SP_ALIGN) {
			ev->sig = L_SIGBUS;
			ev->si_code = L_BUS_ADRALN;
			ev->fi.addr = es.__far;
			return EV_SIGNAL;
		}
		ev->fi.addr = es.__far;
		ev->fi.trap_no = 14;
		ev->fi.error_code = 0;
		if (ec == 0x20)				/* instruction abort */
			ev->fi.error_code |= 4;
		else if ((es.__esr & (1 << 6)) && !(es.__esr & (1 << 8)))
			ev->fi.error_code |= 2;		/* WnR, not cache op */
		return EV_FAULT;
	case EXC_BAD_INSTRUCTION:
		if (ec == 0x18 && emulate_mrs(es.__esr, regs))
			return EV_EMULATED;
		ev->sig = L_SIGILL;
		ev->si_code = L_ILL_ILLOPC;
		ev->fi.addr = regs->gp[HOST_PC];
		return EV_SIGNAL;
	case EXC_ARITHMETIC:
		ev->sig = L_SIGFPE;
		ev->si_code = L_FPE_FLTINV;
		ev->fi.addr = regs->gp[HOST_PC];
		return EV_SIGNAL;
	}

	ev->sig = L_SIGTRAP;
	ev->si_code = L_TRAP_BRKPT;
	ev->fi.addr = regs->gp[HOST_PC];
	return EV_SIGNAL;
}

/* XNU's exit reason (PROC_PIDEXITREASONBASICINFO, proc_info_private.h) */
#define UM_PROC_PIDEXITREASONBASICINFO 25
struct um_exitreason {
	uint32_t ns;
	uint64_t code;
	uint64_t flags;
	uint32_t bufsz;
} __attribute__((packed));

static int stub_dead(struct um_sthread *t, const char *what, int ret)
{
	struct um_exitreason er = { 0 };
	int status = 0;
	pid_t p;

	/* a zombie still has it: macOS kills with a reason (guard, ...) */
	proc_pidinfo(t->stub->pid, UM_PROC_PIDEXITREASONBASICINFO, 0, &er, sizeof(er));
	p = waitpid(t->stub->pid, &status, WNOHANG);
	printk(UM_KERN_ERR "stub %d: lost while %s (%d); wait %d status 0x%x; "
	       "exit reason %u/0x%llx; last pc 0x%llx\n", t->stub->pid, what, ret, p,
	       status, er.ns, (unsigned long long) er.code, this_last.state.__pc);
	return EV_DEAD;
}

/*
 * Run the process in its stub until it makes a system call, faults or is
 * preempted.  On entry and on return the stub is parked.
 */
static int stub_run(struct um_sthread *t, struct uml_pt_regs *regs,
		    struct stub_event *ev, unsigned int *sync_req,
		    unsigned int synced)
{
	arm_thread_state64_t st;
	int ret;

again:
	/* wake-ups from before this run are stale */
	while ((ret = stub_recv(t, 0)) == RECV_WAKE)
		;
	if (ret != RECV_TIMEOUT)
		return stub_dead(t, "message while parked", ret);
	/* page tables changed since the sync (um_tlb_flush_running()) */
	if (__atomic_load_n(sync_req, __ATOMIC_SEQ_CST) != synced)
		return EV_RESYNC;

	if (regs->gp[HOST_TLS] != t->tls &&
	    stub_set_tls(t, regs->gp[HOST_TLS]))
		return stub_dead(t, "setting TLS", 0);
	{
		kern_return_t fkr = put_fp(t, regs);

		if (fkr != KERN_SUCCESS) {
			printk(UM_KERN_ERR "stub %d: put_fp: %s (%d)\n", t->stub->pid,
			       mach_error_string(fkr), fkr);
			return stub_dead(t, "setting FP state", 0);
		}
	}

	regs_to_state(regs, &st);
	this_waiting = t;
	if (stub_reply(t, &st)) {
		this_waiting = NULL;
		return stub_dead(t, "resuming", 0);
	}
	ret = stub_recv(t, -1);
	this_waiting = NULL;

	if (ret == RECV_WAKE) {
		ret = stub_preempt(t, regs);
		if (ret == RECV_WAKE)
			return EV_PREEMPT;
	}
	if (ret != RECV_EXC)
		return stub_dead(t, "waiting", ret);

	/* one of the stub page's own traps, taken for the process's */
	if (this_last.state.__pc == STUB_PARK ||
	    this_last.state.__pc == STUB_TLS_TRAMP_END ||
	    this_last.state.__pc == STUB_THREAD_STARTED)
		sth_dump(t, "stub-internal exception as the process's");

	state_to_regs(&this_last.state, regs);
	if (get_fp(t, regs) != KERN_SUCCESS)
		return stub_dead(t, "getting FP state", 0);

	ret = stub_exception(t, regs, ev);
	/* "msr tpidr_el0, xN" and emulated mrs need no help from the kernel */
	if (ret == EV_SET_TLS || ret == EV_EMULATED)
		goto again;
	return ret;
}

static struct um_stub *stub_by_pid(int pid)
{
	struct um_stub *s;

	for (s = stubs; s; s = s->next)
		if (s->pid == pid)
			return s;
	return NULL;
}

/* stubs_lock held */
static void stub_unlink(struct um_stub *s)
{
	struct um_stub **pp;

	for (pp = &stubs; *pp; pp = &(*pp)->next) {
		if (*pp == s) {
			*pp = s->next;
			break;
		}
	}
}

/* free a stub no longer (or never) on the list */
static void stub_free(struct um_stub *s)
{
	mach_port_t self = mach_task_self();
	int i;

	for (i = 0; i < CONFIG_NR_CPUS; i++) {
		struct um_sthread *t = &s->th[i];

		if (t->reply)
			mach_port_deallocate(self, t->reply);
		if (t->thread)
			mach_port_deallocate(self, t->thread);
		if (t->port) {
			mach_port_deallocate(self, t->port);
			mach_port_mod_refs(self, t->port,
					   MACH_PORT_RIGHT_RECEIVE, -1);
		}
	}
	if (s->task)
		mach_port_deallocate(self, s->task);
	pthread_mutex_destroy(&s->tls_lock);
	free(s);
}

/* Kill a stub process and forget it (os_kill_ptraced_process) */
void um_stub_kill(int pid, int reap)
{
	struct um_stub *s;
	int flags;

	flags = stubs_lock_irqsave();
	s = stub_by_pid(pid);
	if (s)
		stub_unlink(s);
	stubs_unlock_irqrestore(flags);

	kill(pid, SIGKILL);
	if (reap)
		CATCH_EINTR(waitpid(pid, NULL, 0));
	if (s)
		stub_free(s);
}

/*
 * A stub process starts here (main() sees UML_STUB_ARG), with every
 * signal blocked and only the kernel's exception port.  It switches x18
 * to the custom ABI and traps to the kernel, which empties its address
 * space; from then on it runs only UML process code and stub pages.
 */
/* libsystem_kernel: not in the SDK's headers */
extern int mach_vm_reclaim_ring_flush(void *ring, uint32_t num_entries);

/*
 * Have the kernel act now on the memory libmalloc has queued in its
 * deferred-reclamation ring: stub_setup() is about to remove that memory.
 */
static void stub_flush_reclaim_ring(void)
{
	mach_vm_address_t addr = 0;
	mach_vm_size_t size;
	natural_t depth = 0;
	vm_region_submap_info_data_64_t info;
	mach_msg_type_number_t cnt;

	for (;;) {
		cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
		if (mach_vm_region_recurse(mach_task_self(), &addr, &size,
					   &depth, (vm_region_recurse_info_t) &info,
					   &cnt) != KERN_SUCCESS)
			return;
		if (info.user_tag == VM_MEMORY_VM_RECLAIM) {
			mach_vm_reclaim_ring_flush((void *) addr, UINT32_MAX);
			return;
		}
		addr += size;
	}
}

void um_stub_main(void)
{
	os_set_custom_x18_abi_enabled(true);
	stub_flush_reclaim_ring();
	for (;;)
		__asm__ volatile("brk #0x5a7");	/* UM_BRK_FORKED */
}

static char stub_exe[PATH_MAX];
static pthread_once_t stub_exe_once = PTHREAD_ONCE_INIT;

static void stub_exe_init(void)
{
	uint32_t size = sizeof(stub_exe);

	if (_NSGetExecutablePath(stub_exe, &size))
		stub_exe[0] = '\0';
}

/* A receive right with a send right, for a stub thread's exceptions */
static int sthread_port(struct um_sthread *t)
{
	mach_port_t self = mach_task_self();
	kern_return_t kr;

	kr = mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &t->port);
	if (kr == KERN_SUCCESS)
		kr = mach_port_insert_right(self, t->port, t->port,
					    MACH_MSG_TYPE_MAKE_SEND);
	return kr == KERN_SUCCESS ? 0 : -ENOMEM;
}

/* Have the thread's death (the stub's) wake its CPU */
static int sthread_notify_dead(struct um_sthread *t)
{
	mach_port_t prev;

	if (mach_port_request_notification(mach_task_self(), t->thread,
					   MACH_NOTIFY_DEAD_NAME, 1, t->port,
					   MACH_MSG_TYPE_MAKE_SEND_ONCE,
					   &prev) != KERN_SUCCESS)
		return -EINVAL;
	return 0;
}

/* Spawn the stub process; t: its first thread */
static int stub_create(struct um_stub *s, struct um_sthread *t)
{
	char *argv[] = { stub_exe, UM_STUB_ARG, NULL };
	char *envp[] = { NULL };
	posix_spawnattr_t attr;
	sigset_t blocked, dflt;
	pid_t pid;
	int err;

	pthread_once(&stub_exe_once, stub_exe_init);
	if (!stub_exe[0])
		return -ENAMETOOLONG;

	err = sthread_port(t);
	if (err)
		return err;

	/*
	 * Everything blocked but the synchronous signals, left at their
	 * default (fatal) action: UML takes every trap as an exception first,
	 * so they only arise when it is gone, and the stub dies with it
	 * instead of retrying its trap for ever.
	 */
	sigfillset(&blocked);
	sigdelset(&blocked, SIGTRAP);
	sigdelset(&blocked, SIGSEGV);
	sigdelset(&blocked, SIGBUS);
	sigdelset(&blocked, SIGILL);
	sigdelset(&blocked, SIGFPE);
	sigfillset(&dflt);
	err = posix_spawnattr_init(&attr);
	if (err)
		return -ENOMEM;
	posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT |
				 POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
	posix_spawnattr_setsigmask(&attr, &blocked);
	posix_spawnattr_setsigdefault(&attr, &dflt);
	posix_spawnattr_setexceptionports_np(&attr, UM_EXC_MASK, t->port,
					     EXCEPTION_STATE_IDENTITY |
					     MACH_EXCEPTION_CODES,
					     ARM_THREAD_STATE64);
	err = posix_spawn(&pid, stub_exe, NULL, &attr, argv, envp);
	posix_spawnattr_destroy(&attr);
	if (err)
		return -um_darwin_to_linux_errno(err);

	s->pid = pid;
	return 0;
}

/*
 * The end of the host memory that stays in an emptied stub: what macOS does
 * not let a task remove (the dyld shared region and, on macOS 26 and later,
 * a guard of some hundreds of GiB above it) and the reclamation ring kept on
 * purpose.  UML processes must map nothing below it (os_stub_floor()).
 */
static unsigned long stub_floor;

unsigned long os_stub_floor(void)
{
	return stub_floor;
}

static void stub_measure_floor(struct um_stub *s)
{
	mach_vm_address_t addr = 0;

	for (;;) {
		mach_vm_size_t size;
		natural_t depth = 0;
		vm_region_submap_info_data_64_t info;
		mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;

		if (mach_vm_region_recurse(s->task, &addr, &size, &depth,
					   (vm_region_recurse_info_t) &info,
					   &cnt) != KERN_SUCCESS)
			break;
		if (addr >= MACH_VM_MAX_ADDRESS)
			break;
		/* the highest any stub needs (stubs start on any CPU) */
		__atomic_fetch_max(&stub_floor, addr + size,
				   __ATOMIC_RELAXED);
		addr += size;
	}
}

/* Put every region left in an emptied stub on its keep list */
static void stub_keep_rest(struct um_stub *s)
{
	mach_vm_address_t addr = 0;

	s->n_keep = 0;
	for (;;) {
		mach_vm_size_t size;
		natural_t depth = 0;
		vm_region_submap_info_data_64_t info;
		mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;

		if (mach_vm_region_recurse(s->task, &addr, &size, &depth,
					   (vm_region_recurse_info_t) &info,
					   &cnt) != KERN_SUCCESS)
			break;
		if (addr >= MACH_VM_MAX_ADDRESS)
			break;
		um_stub_keep(s, addr, addr + size);
		addr += size;
	}
}

/*
 * The stub pages as mach_vm_write() copies them (whole, aligned pages):
 * constant, so that stubs can be set up on several CPUs at once.
 */
static const uint32_t stub_code_page[UM_KERN_PAGE_SIZE / 4]
	__attribute__((aligned(16384))) = {
	/* STUB_SIGRETURN: mov x8, #__NR_rt_sigreturn; "svc" */
	[0] = 0xd2800008u | (139 << 5), UM_BRK(UM_BRK_SYSCALL),
	/* STUB_PARK */
	[4] = UM_BRK(UM_BRK_PARK),
	/*
	 * STUB_THREAD_START: a stub thread after the first switches itself
	 * to the custom x18 ABI (as os_set_custom_x18_abi_enabled() does:
	 * bit 48 of tpidr_el0) and parks.
	 */
	[8] = 0xd53bd049u,		/* mrs x9, tpidr_el0 */
	0xb2500129u,			/* orr x9, x9, #(1 << 48) */
	0xd51bd049u,			/* msr tpidr_el0, x9 */
	UM_BRK(UM_BRK_PARK),		/* STUB_THREAD_STARTED */
};

static const uint32_t stub_tls_page[UM_KERN_PAGE_SIZE / 4]
	__attribute__((aligned(16384))) = {
	0xd2800043u,			/* mov x3, #2 */
	0xd2b00010u,			/* mov x16, #0x80000000 */
	0xd4001001u,			/* svc #0x80: thread_set_tsd_base(x0) */
	UM_BRK(UM_BRK_TLS_DONE),
};

/* Empty a new stub's address space and give it the stub pages */
static int stub_setup(struct um_stub *s, struct um_sthread *t)
{
	mach_vm_address_t addr = 0, a;
	kern_return_t kr;

	if (sthread_notify_dead(t))
		return -EINVAL;

	/*
	 * Everything goes but libmalloc's "deferred reclamation" ring: the
	 * kernel reads it whenever it likes, and kills the process with a
	 * guard exception (GUARD_TYPE_VIRT_MEMORY,
	 * kGUARD_EXC_RECLAIM_COPYIO_FAILURE) if it cannot.  The stub emptied
	 * it before its first trap (um_stub_main()), so it names no memory
	 * removed here.  map() keeps UML processes off it.
	 */
	for (;;) {
		mach_vm_size_t size;
		natural_t depth = 0;
		vm_region_submap_info_data_64_t info;
		mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;

		if (mach_vm_region_recurse(s->task, &addr, &size, &depth,
					   (vm_region_recurse_info_t) &info,
					   &cnt) != KERN_SUCCESS)
			break;
		if (addr >= MACH_VM_MAX_ADDRESS)
			break;
		if (info.user_tag != VM_MEMORY_VM_RECLAIM)
			mach_vm_deallocate(s->task, addr, size);
		addr += size;
	}
	/*
	 * What is left could not be removed, or is the ring: unmap() must not
	 * try to remove it again.  A deallocation that takes in any of it
	 * fails as a whole, which would leave the rest of the range mapped
	 * (stale host mappings of pages the kernel has since moved or freed).
	 */
	stub_keep_rest(s);
	stub_measure_floor(s);

	a = STUB_CODE;
	kr = mach_vm_allocate(s->task, &a, UM_KERN_PAGE_SIZE, VM_FLAGS_FIXED);
	if (kr == KERN_SUCCESS)
		kr = mach_vm_write(s->task, STUB_CODE,
				   (vm_offset_t) stub_code_page,
				   UM_KERN_PAGE_SIZE);
	if (kr == KERN_SUCCESS)
		kr = mach_vm_protect(s->task, STUB_CODE, UM_KERN_PAGE_SIZE,
				     FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	a = STUB_TLS_TRAMP;
	if (kr == KERN_SUCCESS)
		kr = mach_vm_allocate(s->task, &a, UM_KERN_PAGE_SIZE,
				      VM_FLAGS_FIXED);
	if (kr == KERN_SUCCESS)
		kr = mach_vm_write(s->task, STUB_TLS_TRAMP,
				   (vm_offset_t) stub_tls_page, UM_KERN_PAGE_SIZE);
	if (kr == KERN_SUCCESS)
		kr = mach_vm_protect(s->task, STUB_TLS_TRAMP, UM_KERN_PAGE_SIZE,
				     FALSE, VM_PROT_NONE);
	if (kr != KERN_SUCCESS) {
		mach_vm_address_t ra = STUB_CODE;
		mach_vm_size_t rsz = 0;
		natural_t depth = 0;
		vm_region_submap_info_data_64_t info;
		mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;

		mach_vm_region_recurse(s->task, &ra, &rsz, &depth,
				       (vm_region_recurse_info_t) &info, &cnt);
		printk(UM_KERN_ERR "stub %d: cannot map the stub pages: %s "
		       "(region at 0x%llx+0x%llx prot %x/%x)\n",
		       s->pid, mach_error_string(kr), ra, rsz, info.protection,
		       info.max_protection);
		return -ENOMEM;
	}
	return 0;
}

/*
 * Start the stub's thread for this CPU, parked: the first time this CPU
 * runs the process.
 */
static int sthread_start(struct um_stub *s, struct um_sthread *t)
{
	arm_thread_state64_t st;
	kern_return_t kr;
	thread_act_t th;

	t->stub = s;
	t->tls = ~0UL;
	if (sthread_port(t))
		return -ENOMEM;
	kr = thread_create(s->task, &th);
	if (kr != KERN_SUCCESS) {
		printk(UM_KERN_ERR "stub %d: thread_create: %s\n", s->pid,
		       mach_error_string(kr));
		return -ENOMEM;
	}
	t->thread = th;
	kr = thread_set_exception_ports(th, UM_EXC_MASK, t->port,
					EXCEPTION_STATE_IDENTITY |
					MACH_EXCEPTION_CODES,
					ARM_THREAD_STATE64);
	if (kr == KERN_SUCCESS) {
		memset(&st, 0, sizeof(st));
		st.__pc = STUB_THREAD_START;
		kr = th_set_state(th, ARM_THREAD_STATE64, (thread_state_t) &st,
				  ARM_THREAD_STATE64_COUNT);
	}
	if (kr == KERN_SUCCESS && sthread_notify_dead(t))
		kr = KERN_FAILURE;
	if (kr == KERN_SUCCESS)
		kr = thread_resume(th);
	if (kr != KERN_SUCCESS) {
		printk(UM_KERN_ERR "stub %d: starting a thread: %s\n", s->pid,
		       mach_error_string(kr));
		thread_terminate(th);
		return -EINVAL;
	}
	if (stub_recv_exc(t, 10000) != RECV_EXC ||
	    this_last.type != EXC_BREAKPOINT ||
	    this_last.state.__pc != STUB_THREAD_STARTED) {
		printk(UM_KERN_ERR "stub %d: new thread did not start "
		       "(exception %d at 0x%llx)\n", s->pid, this_last.type,
		       this_last.state.__pc);
		return -EINVAL;
	}
	return 0;
}

/**
 * start_userspace() - prepare a new userspace process
 * @mm_id: The corresponding struct mm_id
 *
 * Forks a stub process for the address space and waits until it is
 * parked in its first exception, emptied.
 *
 * Return: 0, or a negative error number.
 */
int start_userspace(struct mm_id *mm_id)
{
	struct um_sthread *t;
	struct um_stub *s;
	int err;

	mm_id->host = NULL;
	mm_id->pid = -1;
	/* a new mm is a copy of its parent's (dup_mm()), which may be running */
	memset(mm_id->running, 0, sizeof(mm_id->running));
	mm_id->sync_req = 0;

	s = calloc(1, sizeof(*s));
	if (!s)
		return -ENOMEM;
	/* the first thread: this CPU's (any CPU's would do) */
	pthread_mutex_init(&s->tls_lock, NULL);
	t = &s->th[um_this_cpu()];
	t->stub = s;
	t->tls = ~0UL;

	err = stub_create(s, t);
	if (err) {
		printk(UM_KERN_ERR "%s: cannot fork a stub: %d\n", __func__,
		       err);
		stub_free(s);
		return err;
	}

	err = -EINVAL;
	if (stub_recv_exc(t, 10000) != RECV_EXC) {
		printk(UM_KERN_ERR "%s: stub %d did not start\n", __func__,
		       s->pid);
		goto out_kill;
	}
	{
		arm_exception_state64_t es;
		mach_msg_type_number_t cnt = ARM_EXCEPTION_STATE64_COUNT;

		if (th_get_state(t->thread, ARM_EXCEPTION_STATE64,
				     (thread_state_t) &es, &cnt) != KERN_SUCCESS ||
		    this_last.type != EXC_BREAKPOINT ||
		    (es.__esr & 0xffff) != UM_BRK_FORKED) {
			printk(UM_KERN_ERR "%s: stub %d failed to start "
			       "(exception %d at 0x%llx); is the program signed "
			       "with the custom x18 ABI entitlement?\n",
			       __func__, s->pid, this_last.type, this_last.state.__pc);
			goto out_kill;
		}
	}

	err = stub_setup(s, t);
	if (err)
		goto out_kill;

	{
		int flags = stubs_lock_irqsave();

		s->next = stubs;
		stubs = s;
		stubs_unlock_irqrestore(flags);
	}
	mm_id->pid = s->pid;
	mm_id->host = s;
	return 0;

out_kill:
	kill(s->pid, SIGKILL);
	CATCH_EINTR(waitpid(s->pid, NULL, 0));
	stub_free(s);
	return err;
}

/* UML_TRACE_SYSCALLS=1 in the host environment: log every system call */
static int trace_syscalls = -1;

/* per CPU: generations of mm_id->running[cpu] */
static unsigned long run_seq[CONFIG_NR_CPUS];

void userspace(struct uml_pt_regs *regs)
{
	struct stub_event ev;
	unsigned int synced;
	int ret, cpu;

	if (trace_syscalls < 0)
		trace_syscalls = getenv("UML_TRACE_SYSCALLS") != NULL;

	/* Handle any immediate reschedules or signals */
	interrupt_end();

	while (1) {
		struct mm_id *mm_id = current_mm_id();

		struct um_stub *s = mm_id->host;
		struct um_sthread *t;

		if (mm_id->pid < 0 || !s) {
			printk(UM_KERN_ERR "%s: task %d's address space has no stub (pid %d, stub %p): killed\n",
			       __func__, get_current_pid(), mm_id->pid, s);
			fatal_sigsegv();
		}

		/*
		 * No turnstile: CPUs running threads of the process each use
		 * a stub thread of their own.  This one stays on this CPU
		 * until it has run (nothing here sleeps).
		 */
		cpu = um_this_cpu();
		t = &s->th[cpu];
		if (!t->thread && (ret = sthread_start(s, t))) {
			printk(UM_KERN_ERR "%s: stub %d: no thread for CPU %d (%d): killed\n",
			       __func__, s->pid, cpu, ret);
			fatal_sigsegv();
		}

		/*
		 * Sync, then announce that the process runs here, for TLB
		 * shootdowns from other CPUs (um_tlb_flush_running()): from
		 * then on until the thread is parked again, this takes no lock
		 * (a CPU changing page tables waits for it, with their locks
		 * held).  stub_run() checks sync_req again before it resumes
		 * the process.
		 */
		synced = __atomic_load_n(&mm_id->sync_req, __ATOMIC_SEQ_CST);
		current_mm_sync();
		if (s->map_err) {
			printk(UM_KERN_ERR "%s: cannot map 0x%lx into stub %d: %d\n",
			       __func__, s->map_err_addr, s->pid, s->map_err);
			fatal_sigsegv();
		}
		__atomic_store_n(&mm_id->running[cpu],
				 (++run_seq[cpu] << 8) | (cpu + 1),
				 __ATOMIC_SEQ_CST);

		if (__atomic_exchange_n(&t->owner, cpu + 1, __ATOMIC_SEQ_CST))
			sth_dump(t, "already in use");
		sth_log(t, H_RUN, regs->gp[HOST_PC]);
		ret = stub_run(t, regs, &ev, &mm_id->sync_req, synced);
		sth_log(t, H_RUNEND, regs->gp[HOST_PC]);
		if (um_this_cpu() != cpu)
			sth_dump(t, "CPU changed during the run");
		__atomic_store_n(&t->owner, 0, __ATOMIC_SEQ_CST);

		__atomic_store_n(&mm_id->running[cpu], 0, __ATOMIC_SEQ_CST);

		regs->is_user = 1;
		UPT_SYSCALL_NR(regs) = -1; /* Assume: It's not a syscall */

		switch (ret) {
		case EV_SYSCALL:
			if (trace_syscalls)
				printk(UM_KERN_INFO "[%d] syscall %ld (%lx, %lx, %lx, %lx) pc %lx\n",
				       mm_id->pid, regs->gp[HOST_SYSCALLNO],
				       regs->gp[HOST_X0], regs->gp[HOST_X0 + 1],
				       regs->gp[HOST_X0 + 2], regs->gp[HOST_X0 + 3],
				       regs->gp[HOST_PC]);
			handle_syscall(regs);
			if (trace_syscalls)
				printk(UM_KERN_INFO "[%d]   = %lx\n", mm_id->pid,
				       regs->gp[HOST_X0]);
			break;
		case EV_FAULT:
			regs->faultinfo = ev.fi;
			segv(regs->faultinfo, UPT_IP(regs), 1, regs, NULL);
			break;
		case EV_SIGNAL: {
			siginfo_t si;

			memset(&si, 0, sizeof(si));
			si.si_signo = ev.sig;
			si.si_code = ev.si_code;
			regs->faultinfo = ev.fi;
			relay_signal(ev.sig, (struct siginfo *) &si, regs, NULL);
			break;
		}
		case EV_PREEMPT:
		case EV_RESYNC:
			break;
		default:
			printk(UM_KERN_ERR "%s: stub %d died\n", __func__,
			       mm_id->pid);
			fatal_sigsegv();
		}

		interrupt_end();

		/* Avoid -ERESTARTSYS handling in host */
		PT_SYSCALL_NR(regs->gp) = -1;
	}
}

void new_thread(void *stack, jmp_buf *buf, void (*handler)(void))
{
	(*buf)[0].JB_IP = (unsigned long) handler;
	(*buf)[0].JB_SP = (unsigned long) stack + UM_THREAD_SIZE -
		16;	/* arm64: sp 16-byte aligned */
}

#define INIT_JMP_NEW_THREAD 0
#define INIT_JMP_CALLBACK 1
#define INIT_JMP_HALT 2
#define INIT_JMP_REBOOT 3

void switch_threads(jmp_buf *me, jmp_buf *you)
{
	unscheduled_userspace_iterations = 0;

	if (UML_SETJMP(me) == 0)
		UML_LONGJMP(you, 1);
}

static jmp_buf initial_jmpbuf;

/* not __thread (see um_this_cpu()): initial_jmpbuf_lock() serializes */
static void (*cb_proc)(void *arg);
static void *cb_arg;
static jmp_buf *cb_back;

int start_idle_thread(void *stack, jmp_buf *switch_buf)
{
	int n;

	set_handler(SIGWINCH);

	/*
	 * Can't use UML_SETJMP or UML_LONGJMP here because they save
	 * and restore signals, with the possible side-effect of
	 * trying to handle any signals which came when they were
	 * blocked, which can't be done on this stack.
	 * Signals must be blocked when jumping back here and restored
	 * after returning to the jumper.
	 */
	n = setjmp(initial_jmpbuf);
	switch (n) {
	case INIT_JMP_NEW_THREAD:
		(*switch_buf)[0].JB_IP = (unsigned long) uml_finishsetup;
		(*switch_buf)[0].JB_SP = (unsigned long) stack +
			UM_THREAD_SIZE - 16;	/* arm64: sp 16-byte aligned */
		break;
	case INIT_JMP_CALLBACK:
		(*cb_proc)(cb_arg);
		longjmp(*cb_back, 1);
		break;
	case INIT_JMP_HALT:
		kmalloc_ok = 0;
		return 0;
	case INIT_JMP_REBOOT:
		kmalloc_ok = 0;
		return 1;
	default:
		printk(UM_KERN_ERR "Bad sigsetjmp return in %s - %d\n",
		       __func__, n);
		fatal_sigsegv();
	}
	longjmp(*switch_buf, 1);

	/* unreachable */
	printk(UM_KERN_ERR "impossible long jump!");
	fatal_sigsegv();
	return 0;
}

void initial_thread_cb_skas(void (*proc)(void *), void *arg)
{
	jmp_buf here;

	cb_proc = proc;
	cb_arg = arg;
	cb_back = &here;

	initial_jmpbuf_lock();
	if (UML_SETJMP(&here) == 0)
		UML_LONGJMP(&initial_jmpbuf, INIT_JMP_CALLBACK);
	initial_jmpbuf_unlock();

	cb_proc = NULL;
	cb_arg = NULL;
	cb_back = NULL;
}

void halt_skas(void)
{
	initial_jmpbuf_lock();
	UML_LONGJMP(&initial_jmpbuf, INIT_JMP_HALT);
	/* unreachable */
}

static bool noreboot;

static int __init noreboot_cmd_param(char *str, int *add)
{
	*add = 0;
	noreboot = true;
	return 0;
}

__uml_setup("noreboot", noreboot_cmd_param,
"noreboot\n"
"    Rather than rebooting, exit always, akin to QEMU's -no-reboot option.\n"
"    This is useful if you're using CONFIG_PANIC_TIMEOUT in order to catch\n"
"    crashes in CI\n\n");

void reboot_skas(void)
{
	initial_jmpbuf_lock();
	UML_LONGJMP(&initial_jmpbuf, noreboot ? INIT_JMP_HALT : INIT_JMP_REBOOT);
	/* unreachable */
}
