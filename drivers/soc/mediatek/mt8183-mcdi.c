// SPDX-License-Identifier: GPL-2.0
/*
 * MT8183 MCDI controller setup, for MediaTek's vendor TF-A
 *
 * On MT8183 the CPU power-down that PSCI CPU_SUSPEND idle states ask for is
 * carried out by the MCDI ("multi-core deep idle") task on the SSPM, which
 * the kernel talks to through SSPM mailbox 3. Chromebook TF-A drives it from
 * EL3. MediaTek's vendor TF-A, as found on Amazon's tablets, leaves part of
 * that to the kernel: until the mask of available CPUs is written to the
 * mailbox, the SSPM ignores CPUs asking to be powered down, a CPU entering
 * a power-down idle state never comes back, and the system hangs.
 *
 * Do what MediaTek's kernel driver does for CPU power-down: publish the
 * online CPUs (and clear the isolation and buck-off masks) before cpuidle
 * starts, and keep CPUs out of power-down idle states while a CPU is
 * brought up or taken down. CPU_OFF doesn't power a hotplugged CPU down
 * with this firmware either: like MediaTek's kernel, ask for that with a
 * SiP call once the CPU is dead, or CPU_ON never brings it back, and for
 * the cluster once its last CPU is.
 *
 * Cluster power-down needs one more thing from the kernel: the last CPU of
 * a cluster to go idle tells the controller that the cluster may power off
 * ("CAN_POWER_OFF"). TF-A still only prepares the cluster, and flags that
 * to the controller, when PSCI coordination has every CPU of the cluster
 * asking for the cluster state. cpuidle-psci has no hook for that, so the
 * cluster states' enter callbacks are wrapped here once they exist. Until
 * then a latency limit keeps CPUs out of them. mt8183_mcdi.cluster_off=0
 * starts them disabled (per CPU, from sysfs) instead.
 *
 * With every CPU powered down in suspend-to-idle only some wake sources get
 * through (the power key does, the RTC alarm doesn't), so power-down states
 * are kept off over system suspend as well.
 *
 * Copyright (c) 2026 Toshit Chawda <r58playz@gmail.com>
 */

#define pr_fmt(fmt) "mt8183-mcdi: " fmt

#include <linux/arm-smccc.h>
#include <linux/bits.h>
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/cpuidle.h>
#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include <linux/iopoll.h>
#include <linux/irqchip/arm-gic-v3.h>
#include <linux/moduleparam.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/panic_notifier.h>
#include <linux/pm_qos.h>
#include <linux/reboot.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/topology.h>

#define MTK_SIP_POWER_DOWN_CLUSTER	0xc2000215
#define MTK_SIP_POWER_DOWN_CORE		0xc2000218

/* Mailbox slots, 32 bits each; the DT window covers the first 16 */
#define MCDI_CLUSTER_CAN_POWER_OFF(c)	((0 + (c)) * 4)
#define MCDI_BUCK_POWER_OFF_MASK	(2 * 4)
#define MCDI_AVAIL_CPU_MASK		(7 * 4)
#define MCDI_CPU_CLUSTER_PWR_STAT	(8 * 4)
#define MCDI_CPU_ISOLATION_MASK		(12 * 4)

#define MCDI_MBOX_SLOTS			16

#define MCDI_NR_CPUS			8
#define MCDI_NR_CLUSTERS		2
#define MCDI_CPUS_OFF			GENMASK(MCDI_NR_CPUS - 1, 0)

/* Between CPU (200 us) and cluster (400 us) exit latency */
#define MCDI_NO_CLUSTER_LATENCY_US	300

static void __iomem *mcdi_mbox;
static struct pm_qos_request mcdi_qos;
static struct pm_qos_request mcdi_boot_qos;

static bool cluster_off = true;
module_param(cluster_off, bool, 0444);
MODULE_PARM_DESC(cluster_off, "Enable the cluster power-down idle states at boot (default: on)");

static unsigned int max_down;
module_param(max_down, uint, 0444);
MODULE_PARM_DESC(max_down, "Most CPUs allowed in a power-down idle state at once, the others idle in WFI (default 0: no limit)");

static bool cpu_off = true;
module_param(cpu_off, bool, 0444);
MODULE_PARM_DESC(cpu_off, "Enable the CPU power-down idle state at boot (default: on); off starts every state past WFI disabled, enable per CPU from sysfs");

/*
 * Cluster of each CPU and the CPUs of each cluster, from the topology at
 * boot: a dying CPU's own topology masks are already reset to just itself
 * by the time its dead callbacks run.
 */
static int mcdi_cluster_of[MCDI_NR_CPUS];
static struct cpumask mcdi_cluster_cpus[MCDI_NR_CLUSTERS];
static atomic_t mcdi_cluster_idle[MCDI_NR_CLUSTERS];
static int (*mcdi_psci_enter)(struct cpuidle_device *dev,
			      struct cpuidle_driver *drv, int idx);

/* Slot names from MediaTek's TF-A (plat/mediatek/mt8183/include/sspm_reg.h) */
static const struct debugfs_reg32 mcdi_regs[MCDI_MBOX_SLOTS] = {
	{ "cluster0_can_power_off", 0 * 4 },
	{ "cluster1_can_power_off", 1 * 4 },
	{ "buck_power_off_mask", 2 * 4 },
	{ "cluster0_atf_action_done", 3 * 4 },
	{ "cluster1_atf_action_done", 4 * 4 },
	{ "bootaddr", 5 * 4 },
	{ "pause_action", 6 * 4 },
	{ "avail_cpu_mask", 7 * 4 },
	{ "cpu_cluster_pwr_stat", 8 * 4 },
	{ "action_stat", 9 * 4 },
	{ "cluster0_cnt", 10 * 4 },
	{ "cluster1_cnt", 11 * 4 },
	{ "cpu_isolation_mask", 12 * 4 },
	{ "pause_ack", 13 * 4 },
	{ "pending_on_event", 14 * 4 },
	{ "prof_cmd", 15 * 4 },
};
static struct debugfs_regset32 mcdi_regset = {
	.regs = mcdi_regs,
	.nregs = MCDI_MBOX_SLOTS,
};

/* One line per non-zero slot, so a stale value from before this kernel shows */
static void mcdi_log_mailbox(const char *when)
{
	int i;

	for (i = 0; i < MCDI_MBOX_SLOTS; i++) {
		u32 val = readl(mcdi_mbox + mcdi_regs[i].offset);

		if (val)
			pr_info("mailbox %s: %s = %#x\n", when,
				mcdi_regs[i].name, val);
	}
}

static void mcdi_publish_online_cpus(void)
{
	writel(cpumask_bits(cpu_online_mask)[0] & GENMASK(MCDI_NR_CPUS - 1, 0),
	       mcdi_mbox + MCDI_AVAIL_CPU_MASK);
}

/* Keep CPUs out of power-down idle while CPUs come and go */
static void mcdi_hold(void)
{
	u32 stat;

	/* A zero latency limit wakes all idle CPUs and keeps them in WFI */
	cpu_latency_qos_update_request(&mcdi_qos, 0);

	if (readl_poll_timeout(mcdi_mbox + MCDI_CPU_CLUSTER_PWR_STAT, stat,
			       !(stat & MCDI_CPUS_OFF), 10, 10000))
		pr_warn("CPUs still powered down: %#x\n", stat);
}

static void mcdi_release(void)
{
	mcdi_publish_online_cpus();
	cpu_latency_qos_update_request(&mcdi_qos, PM_QOS_DEFAULT_VALUE);
}

/* Bring-up: hold on the control CPU, release once the new CPU is online */
static int mcdi_cpu_prepare(unsigned int cpu)
{
	mcdi_hold();
	return 0;
}

static int mcdi_cpu_online(unsigned int cpu)
{
	mcdi_release();
	return 0;
}

/* Take-down: hold on the outgoing CPU, release once it is dead */
static int mcdi_cpu_offline(unsigned int cpu)
{
	mcdi_hold();
	return 0;
}

static int mcdi_cpu_dead(unsigned int cpu)
{
	struct arm_smccc_res res;
	int cluster;

	arm_smccc_smc(MTK_SIP_POWER_DOWN_CORE, cpu, 0, 0, 0, 0, 0, 0, &res);
	if (res.a0)
		pr_warn("CPU%u: power-down call failed: %ld\n", cpu, (long)res.a0);

	/*
	 * The last CPU of a cluster: power the cluster down too, or it stays
	 * on (and the SPM never gets to system suspend). CPU_ON brings it
	 * back by itself.
	 */
	cluster = cpu < MCDI_NR_CPUS ? mcdi_cluster_of[cpu] : -1;
	if (cluster >= 0 &&
	    !cpumask_intersects(&mcdi_cluster_cpus[cluster], cpu_online_mask)) {
		arm_smccc_smc(MTK_SIP_POWER_DOWN_CLUSTER, cluster,
			      0, 0, 0, 0, 0, 0, &res);
		if (res.a0)
			pr_warn("cluster %d: power-down call failed: %ld\n",
				cluster, (long)res.a0);
	}

	mcdi_release();
	return 0;
}

/* Disable or re-enable every idle state past WFI on all CPUs */
static void mcdi_power_down_states(bool enable)
{
	struct cpuidle_driver *drv, *done = NULL;
	unsigned int cpu;
	int i;

	for_each_possible_cpu(cpu) {
		drv = cpuidle_get_cpu_driver(per_cpu(cpuidle_devices, cpu));
		if (!drv || drv == done)
			continue;
		for (i = 1; i < drv->state_count; i++)
			cpuidle_driver_state_disabled(drv, i, !enable);
		done = drv;
	}
}

static int __cpuidle mcdi_enter_cluster_state(struct cpuidle_device *dev,
					      struct cpuidle_driver *drv, int idx)
{
	int cluster = mcdi_cluster_of[dev->cpu];
	atomic_t *idle = &mcdi_cluster_idle[cluster];
	int ret;

	/* The last CPU of the cluster in lets the controller power it off */
	if (atomic_inc_return(idle) ==
	    cpumask_weight_and(cpu_online_mask, &mcdi_cluster_cpus[cluster]))
		writel(1, mcdi_mbox + MCDI_CLUSTER_CAN_POWER_OFF(cluster));

	ret = mcdi_psci_enter(dev, drv, idx);

	atomic_dec(idle);

	return ret;
}

/*
 * MediaTek's TF-A saves every CPU's GIC redistributor state into one
 * context shared by all CPUs (fixed upstream for mt8183 in TF-A commits
 * 1943dc961b "save GICR context per core" and 9b66c5eba5, Nov 2026: "a
 * core may end up restoring state that was saved by another core"), and
 * the SSPM powers a cluster down once all its CPUs are. max_down=N keeps
 * more than N CPUs from being in the PSCI power-down path at once: a slot
 * is taken before the CPU asks for power-down and given back once it is
 * back from it, i.e. after its restore is done; a CPU that doesn't get one
 * idles in WFI (the cpuidle core accounts the state returned). N=1 means no
 * two saves or restores can overlap, N=3 that no four-CPU cluster can be
 * empty.
 */
static atomic_t mcdi_down = ATOMIC_INIT(0);

static bool __cpuidle mcdi_down_get(void)
{
	if (atomic_inc_return_acquire(&mcdi_down) <= max_down)
		return true;
	atomic_dec(&mcdi_down);
	return false;
}

static int __cpuidle mcdi_enter_cpu_state(struct cpuidle_device *dev,
					  struct cpuidle_driver *drv, int idx)
{
	int ret;

	if (!mcdi_down_get())
		return mcdi_psci_enter(dev, drv, 0);

	ret = mcdi_psci_enter(dev, drv, idx);
	atomic_dec_return_release(&mcdi_down);

	return ret;
}

static int __cpuidle mcdi_enter_cluster_state_limited(struct cpuidle_device *dev,
						      struct cpuidle_driver *drv,
						      int idx)
{
	int ret;

	if (!mcdi_down_get())
		return mcdi_psci_enter(dev, drv, 0);

	ret = mcdi_enter_cluster_state(dev, drv, idx);
	atomic_dec_return_release(&mcdi_down);

	return ret;
}

/*
 * Wrap the idle states of one CPU's cpuidle driver, and start the states
 * the module parameters turn off disabled from the user side
 */
static int mcdi_hook_cluster_states(unsigned int cpu)
{
	struct cpuidle_device *dev = per_cpu(cpuidle_devices, cpu);
	struct cpuidle_driver *drv = cpuidle_get_cpu_driver(dev);
	int i, n = 0;

	if (!dev || !drv || cpu >= MCDI_NR_CPUS || mcdi_cluster_of[cpu] < 0)
		return 0;

	for (i = 1; i < drv->state_count; i++) {
		struct cpuidle_state *state = &drv->states[i];
		bool cluster = strstarts(state->name, "cluster-");
		int (*wrapper)(struct cpuidle_device *, struct cpuidle_driver *, int);

		if (cluster)
			wrapper = max_down ? mcdi_enter_cluster_state_limited
					   : mcdi_enter_cluster_state;
		else
			wrapper = max_down ? mcdi_enter_cpu_state : NULL;

		if (wrapper && state->enter != wrapper) {
			if (mcdi_psci_enter && state->enter != mcdi_psci_enter) {
				pr_warn("CPU%u %s: unexpected enter callback\n",
					cpu, state->name);
				continue;
			}
			mcdi_psci_enter = state->enter;
			WRITE_ONCE(state->enter, wrapper);
		}
		if (cluster)
			n++;

		if (!cpu_off || (cluster && !cluster_off))
			dev->states_usage[i].disable |= CPUIDLE_STATE_DISABLED_BY_USER;
	}

	return n;
}

static int mcdi_pm_notifier(struct notifier_block *nb, unsigned long action,
			    void *data)
{
	switch (action) {
	case PM_SUSPEND_PREPARE:
		mcdi_power_down_states(false);
		break;
	case PM_POST_SUSPEND:
		mcdi_power_down_states(true);
		break;
	}

	return NOTIFY_OK;
}

static struct notifier_block mcdi_pm_nb = {
	.notifier_call = mcdi_pm_notifier,
};

/*
 * Nothing needs a CPU powered down once the system is going down: keep
 * every CPU in WFI, and wait for the controller to have powered the
 * sleeping ones back up, so the reset (or the next kernel after kexec)
 * never has to wake one the controller considers off.
 */
static int mcdi_reboot_notifier(struct notifier_block *nb, unsigned long action,
				void *data)
{
	mcdi_hold();

	return NOTIFY_DONE;
}

static struct notifier_block mcdi_reboot_nb = {
	.notifier_call = mcdi_reboot_notifier,
};

/*
 * What a CPU that never comes back from a power-down state looks like from
 * outside: the SSPM's view (the mailbox) and the GIC's (that CPU's
 * redistributor, which another CPU can read). Printed from the panic path,
 * so a hang that is turned into a panic saves them. Each redistributor line
 * is printed before it is read, so a read that hangs shows where.
 */
static void __iomem *mcdi_rd[MCDI_NR_CPUS];

static void mcdi_map_redistributors(void)
{
	struct device_node *gic = of_find_compatible_node(NULL, NULL, "arm,gic-v3");
	void __iomem *rd, *end;
	struct resource res;
	u32 stride = 0;
	unsigned int cpu;

	if (!gic)
		return;
	of_property_read_u32(gic, "redistributor-stride", &stride);
	if (of_address_to_resource(gic, 1, &res)) {
		of_node_put(gic);
		return;
	}
	rd = of_iomap(gic, 1);
	of_node_put(gic);
	end = rd + resource_size(&res);

	while (rd && rd + SZ_128K <= end) {
		u64 typer = lo_hi_readq(rd + GICR_TYPER);

		for_each_possible_cpu(cpu) {
			struct device_node *cn = of_get_cpu_node(cpu, NULL);
			u64 hwid = cn ? of_get_cpu_hwid(cn, 0) : ~0ULL;

			of_node_put(cn);
			if (cpu < MCDI_NR_CPUS &&
			    typer >> 32 == ((hwid & GENMASK_ULL(23, 0)) |
					    (hwid >> 32 & 0xff) << 24))
				mcdi_rd[cpu] = rd;
		}
		if (typer & GICR_TYPER_LAST)
			break;
		rd += stride ?: ((typer & GICR_TYPER_VLPIS) ? SZ_256K : SZ_128K);
	}
}

static int mcdi_panic_notifier(struct notifier_block *nb, unsigned long action,
			       void *data)
{
	unsigned int cpu;
	int i;

	pr_emerg("panic: mailbox\n");
	for (i = 0; i < MCDI_MBOX_SLOTS; i++)
		pr_emerg("  %s = %#x\n", mcdi_regs[i].name,
			 readl(mcdi_mbox + mcdi_regs[i].offset));

	for (cpu = 0; cpu < MCDI_NR_CPUS; cpu++) {
		void __iomem *rd = mcdi_rd[cpu], *sgi;

		if (!rd)
			continue;
		sgi = rd + SZ_64K;
		pr_emerg("panic: GICR of CPU%u (online %d)\n", cpu, cpu_online(cpu));
		pr_emerg("  CTLR %#x WAKER %#x\n", readl(rd + GICR_CTLR),
			 readl(rd + GICR_WAKER));
		pr_emerg("  IGROUPR0 %#x IGRPMODR0 %#x ISENABLER0 %#x ISPENDR0 %#x ISACTIVER0 %#x\n",
			 readl(sgi + GICR_IGROUPR0), readl(sgi + GICR_IGRPMODR0),
			 readl(sgi + GICR_ISENABLER0), readl(sgi + GICR_ISPENDR0),
			 readl(sgi + GICR_ISACTIVER0));
		pr_emerg("  ICFGR0 %#x ICFGR1 %#x IPRIORITYR0-7 %08x %08x %08x %08x %08x %08x %08x %08x\n",
			 readl(sgi + GICR_ICFGR0), readl(sgi + GICR_ICFGR0 + 4),
			 readl(sgi + GICR_IPRIORITYR0), readl(sgi + GICR_IPRIORITYR0 + 4),
			 readl(sgi + GICR_IPRIORITYR0 + 8), readl(sgi + GICR_IPRIORITYR0 + 12),
			 readl(sgi + GICR_IPRIORITYR0 + 16), readl(sgi + GICR_IPRIORITYR0 + 20),
			 readl(sgi + GICR_IPRIORITYR0 + 24), readl(sgi + GICR_IPRIORITYR0 + 28));
	}

	return NOTIFY_DONE;
}

static struct notifier_block mcdi_panic_nb = {
	.notifier_call = mcdi_panic_notifier,
};

/*
 * Before device_initcall, where cpuidle-psci registers the idle states:
 * the mailbox has to be set up before any CPU enters one.
 */
static int __init mt8183_mcdi_init(void)
{
	struct device_node *np;
	unsigned int cpu;
	int c, ret;

	np = of_find_compatible_node(NULL, NULL, "mediatek,mt8183-mcdi-mbox");
	if (!np)
		return 0;
	if (!of_device_is_available(np)) {
		of_node_put(np);
		return 0;
	}

	mcdi_mbox = of_iomap(np, 0);
	of_node_put(np);
	if (!mcdi_mbox)
		return -ENOMEM;

	cpu_latency_qos_add_request(&mcdi_qos, PM_QOS_DEFAULT_VALUE);
	/*
	 * No cluster states until their enter callbacks are wrapped, and no
	 * idle states at all until the user-side disable is in place when
	 * cpu_off=0 (a zero limit keeps the CPUs in WFI)
	 */
	cpu_latency_qos_add_request(&mcdi_boot_qos,
				    cpu_off ? MCDI_NO_CLUSTER_LATENCY_US : 0);

	cpus_read_lock();
	for (cpu = 0; cpu < MCDI_NR_CPUS; cpu++) {
		int cluster = cpu_possible(cpu) ? topology_cluster_id(cpu) : -1;

		if (cluster < 0 || cluster >= MCDI_NR_CLUSTERS) {
			mcdi_cluster_of[cpu] = -1;
			continue;
		}
		mcdi_cluster_of[cpu] = cluster;
		cpumask_set_cpu(cpu, &mcdi_cluster_cpus[cluster]);
	}

	mcdi_log_mailbox("at init");

	/*
	 * A previous kernel (kexec, or a reset that leaves the SSPM running)
	 * can leave a cluster flagged as allowed to power off.
	 */
	for (c = 0; c < MCDI_NR_CLUSTERS; c++)
		writel(0, mcdi_mbox + MCDI_CLUSTER_CAN_POWER_OFF(c));
	writel(0, mcdi_mbox + MCDI_CPU_ISOLATION_MASK);
	writel(0, mcdi_mbox + MCDI_BUCK_POWER_OFF_MASK);
	mcdi_publish_online_cpus();

	ret = cpuhp_setup_state_nocalls_cpuslocked(CPUHP_BP_PREPARE_DYN,
						   "soc/mt8183-mcdi:prepare",
						   mcdi_cpu_prepare, mcdi_cpu_dead);
	if (ret >= 0)
		ret = cpuhp_setup_state_nocalls_cpuslocked(CPUHP_AP_ONLINE_DYN,
							   "soc/mt8183-mcdi:online",
							   mcdi_cpu_online,
							   mcdi_cpu_offline);
	cpus_read_unlock();
	if (ret < 0) {
		pr_err("failed to set up CPU hotplug callbacks: %d\n", ret);
		return ret;
	}

	register_pm_notifier(&mcdi_pm_nb);
	register_reboot_notifier(&mcdi_reboot_nb);

	pr_info("available CPUs %#x published to the MCDI controller\n",
		readl(mcdi_mbox + MCDI_AVAIL_CPU_MASK));
	return 0;
}
subsys_initcall(mt8183_mcdi_init);

/* After cpuidle-psci (subsys_initcall) has registered the idle states */
static int __init mt8183_mcdi_cluster_init(void)
{
	unsigned int cpu;
	int n = 0;

	if (!mcdi_mbox)
		return 0;

	for_each_possible_cpu(cpu)
		n += mcdi_hook_cluster_states(cpu);

	cpu_latency_qos_remove_request(&mcdi_boot_qos);

	if (n)
		pr_info("cluster power-down: %d idle states, %s\n", n,
			cluster_off && cpu_off ? "enabled" : "disabled (enable from sysfs)");
	if (!cpu_off)
		pr_info("CPU power-down idle states disabled (enable from sysfs)\n");
	if (max_down)
		pr_info("at most %u CPUs may power down at once\n", max_down);

	mcdi_map_redistributors();
	atomic_notifier_chain_register(&panic_notifier_list, &mcdi_panic_nb);

	mcdi_regset.base = mcdi_mbox;
	debugfs_create_regset32("mailbox", 0400,
				debugfs_create_dir("mt8183-mcdi", NULL),
				&mcdi_regset);
	return 0;
}
late_initcall(mt8183_mcdi_cluster_init);
