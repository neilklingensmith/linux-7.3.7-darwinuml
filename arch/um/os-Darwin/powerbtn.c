// SPDX-License-Identifier: GPL-2.0
/*
 * A power button for the host (kernel side).
 *
 * SIGTERM to the UML process is a press of it: the guest powers off in
 * order (orderly_poweroff(): /sbin/poweroff, so systemd stops services and
 * unmounts), as a machine does on an ACPI power button, rather than the
 * process just ending with the disk image mid-write.  A second SIGTERM
 * ends it at once, as one did before (powerbtn_user.c).  An app or a
 * script can ask for a clean shutdown with kill -TERM, and still force one.
 */
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/printk.h>
#include <linux/reboot.h>
#include <irq_kern.h>
#include <os.h>

static int powerbtn_fd = -1;

static irqreturn_t powerbtn_interrupt(int irq, void *data)
{
	char buf[16];
	bool pressed = false;

	while (os_read_file(powerbtn_fd, buf, sizeof(buf)) > 0)
		pressed = true;
	if (pressed) {
		pr_info("host asks for a power-off (SIGTERM; a second one ends UML at once)\n");
		orderly_poweroff(true);
	}
	return IRQ_HANDLED;
}

static int __init powerbtn_init(void)
{
	int fd = os_power_button(), ret;

	if (fd < 0) {
		pr_warn("no power button: %d\n", fd);
		return 0;
	}
	powerbtn_fd = fd;
	ret = um_request_irq(UM_IRQ_ALLOC, fd, IRQ_READ, powerbtn_interrupt, 0,
			     "power-button", NULL);
	if (ret < 0)
		pr_warn("no power button: irq %d\n", ret);
	else
		os_power_button_arm();
	return 0;
}
late_initcall(powerbtn_init);
