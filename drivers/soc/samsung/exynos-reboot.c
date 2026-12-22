/*
 * Copyright (c) 2015 Samsung Electronics Co., Ltd.
 *	      http://www.samsung.com/
 *
 * Exynos - Support SoC specific Reboot
 * Author: Hosung Kim <hosung0.kim@samsung.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/input.h>
#include <linux/delay.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/soc/samsung/exynos-soc.h>
#include <linux/debug-snapshot.h>
#include <asm/cacheflush.h>

#ifdef CONFIG_EXYNOS_ACPM
#include <soc/samsung/acpm_ipc_ctrl.h>
#endif
#include <soc/samsung/exynos-pmu.h>

extern void (*arm_pm_restart)(enum reboot_mode reboot_mode, const char *cmd);
static void __iomem *exynos_pmu_base = NULL;
static struct device *exynos_reboot_dev;

static const char * const little_cores[] = {
	"arm,ananke",
	NULL,
};

static const char * const big_cores[] = {
	"arm,mongoose",
	"arm,meerkat",
	"arm,cortex-a73",
	NULL,
};

static bool is_what_cpu(struct device_node *cn, const char * const *cores)
{
	const char * const *lc;
	for (lc = (const char * const *)cores; *lc; lc++)
		if (of_device_is_compatible(cn, *lc))
			return true;
	return false;
}

int soc_has_little(void)
{
	struct device_node *cn = NULL;
	u32 little_cpu_cnt = 0;

	while ((cn = of_find_node_by_type(cn, "cpu"))) {
		if (is_what_cpu(cn, little_cores))
			little_cpu_cnt++;
	}
	return little_cpu_cnt;

}

int soc_has_big(void)
{
	struct device_node *cn = NULL;
	u32 big_cpu_cnt = 0;

	/* find arm,mongoose compatable in device tree */
	while ((cn = of_find_node_by_type(cn, "cpu"))) {
		if (is_what_cpu(cn, big_cores))
			big_cpu_cnt++;
	}
	return big_cpu_cnt;
}

#define CPU_RESET_DISABLE_FROM_SOFTRESET	(0x041C)
#define CPU_RESET_DISABLE_FROM_WDTRESET		(0x0414)
#define BIG_CPU0_RESET				(0x3C0C)
#define BIG_NONCPU_ETC_RESET			(0x3C8C)
#define LITTLE_CPU0_ETC_RESET			(0x3C4C)
#if defined(CONFIG_SOC_EXYNOS9810) || defined(CONFIG_SOC_EXYNOS9610)
#define SWRESET					(0x0400)
#define RST_STAT				(0x0404)
#define SWRESET_TRIGGER				(1 << 0)
#define PS_HOLD_CONTROL				(0x330C)
#else
#define SWRESET					(0x3A00)
#define RST_STAT				(0x0404)
#define SWRESET_TRIGGER				(1 << 1)
#define PS_HOLD_CONTROL				(0x030C)
#endif
#define RESET_SEQUENCER_CONFIGURATION		(0x0500)
#define PS_HOLD_EN				(1 << 8)
#define EXYNOS_PMU_INFORM2			(0x0808)
#define EXYNOS_PMU_INFORM3			(0x080C)
#define EXYNOS_PMU_SYSIP_DAT0			(0x0810)

#define SEC_REBOOT_END_OFFSET			(16)
#define SEC_REBOOT_NORMAL			(0x4E)
#define SEC_RESET_REASON_9610_UNKNOWN		(0x12345670)
#define SEC_RESET_REASON_9610_DOWNLOAD		(0x12345671)
#define SEC_RESET_REASON_9610_RECOVERY		(0x12345674)
#define SEC_RESET_REASON_9610_BOOTLOADER	(0x1234567D)

#define INFORM_NONE		0x0
#define INFORM_RAMDUMP		0xd
#define INFORM_RECOVERY		0xf

#define REBOOT_MODE_NORMAL		0x00
#define REBOOT_MODE_CHARGE		0x0A
/* Reboot into fastboot mode */
#define REBOOT_MODE_FASTBOOT		0xFC
/* Reboot into recovery */
#define REBOOT_MODE_RECOVERY		0xFF

#if !defined(CONFIG_SEC_REBOOT)
#ifdef CONFIG_OF
static void exynos_power_off(void)
{
	int poweroff_try = 0;
	int power_gpio = -1;
	unsigned int keycode = 0;
	struct device_node *np, *pp;

	np = of_find_node_by_path("/gpio_keys");
	if (!np)
		return;

	for_each_child_of_node(np, pp) {
		if (!of_find_property(pp, "gpios", NULL))
			continue;
		of_property_read_u32(pp, "linux,code", &keycode);
		if (keycode == KEY_POWER) {
			dev_info(exynos_reboot_dev, "%s: <%u>\n", __func__,  keycode);
			power_gpio = of_get_gpio(pp, 0);
			break;
		}
	}

	of_node_put(np);

	if (!gpio_is_valid(power_gpio)) {
		dev_err(exynos_reboot_dev, "Couldn't find power key node\n");
		return;
	}

	while (1) {
		/* wait for power button release */
		if (gpio_get_value(power_gpio)) {
#ifdef CONFIG_EXYNOS_ACPM
			exynos_acpm_reboot();
#endif
			dbg_snapshot_scratch_clear();
			dev_emerg(exynos_reboot_dev, "%s: Set PS_HOLD Low.\n", __func__);
			exynos_pmu_update(PS_HOLD_CONTROL, PS_HOLD_EN, 0);
			++poweroff_try;
			dev_emerg(exynos_reboot_dev, "%s: Should not reach here! (poweroff_try:%d)\n",
				 __func__, poweroff_try);
		} else {
			/* if power button is not released, wait and check TA again */
			dev_info(exynos_reboot_dev, "%s: PowerButton is not released.\n", __func__);
		}
		mdelay(1000);
	}
}
#else
static void exynos_power_off(void)
{
	dev_info(exynos_reboot_dev, "Exynos power off does not support.\n");
}
#endif
#endif

static void exynos_reboot(enum reboot_mode mode, const char *cmd)
{
	u32 soc_id, revision;
	void __iomem *addr;

	if (!exynos_pmu_base)
		return;
#ifdef CONFIG_EXYNOS_ACPM
	exynos_acpm_reboot();
#endif
	dev_emerg(exynos_reboot_dev, "reboot cmd: %s\n", cmd);

	addr = exynos_pmu_base + EXYNOS_PMU_SYSIP_DAT0;
#ifdef CONFIG_SOC_EXYNOS9610
	/* Prevent LPM mode on S-Boot */
	exynos_pmu_update(EXYNOS_PMU_INFORM2, 0xFF << SEC_REBOOT_END_OFFSET,
			  SEC_REBOOT_NORMAL << SEC_REBOOT_END_OFFSET);
	if (cmd) {
		if (!strncmp(cmd, "recovery", 8) || !strncmp(cmd, "panic", 5) ||
		    strstr(cmd, "failed")) {
			dev_emerg(exynos_reboot_dev, "Setting S-Boot recovery reboot reason (0x%x)\n",
				  SEC_RESET_REASON_9610_RECOVERY);
			exynos_pmu_write(EXYNOS_PMU_INFORM3, SEC_RESET_REASON_9610_RECOVERY);
		} else if (!strcmp(cmd, "download")) {
			exynos_pmu_write(EXYNOS_PMU_INFORM3, SEC_RESET_REASON_9610_DOWNLOAD);
		} else if (!strcmp(cmd, "bootloader") || !strcmp(cmd, "bl") ||
			   !strcmp(cmd, "fastboot") || !strcmp(cmd, "fb")) {
			exynos_pmu_write(EXYNOS_PMU_INFORM3, SEC_RESET_REASON_9610_BOOTLOADER);
		} else {
			exynos_pmu_write(EXYNOS_PMU_INFORM3, SEC_RESET_REASON_9610_UNKNOWN);
		}
	} else {
		exynos_pmu_write(EXYNOS_PMU_INFORM3, SEC_RESET_REASON_9610_UNKNOWN);
	}
#else
	if (cmd) {
		if (!strcmp((char *)cmd, "charge")) {
			__raw_writel(REBOOT_MODE_CHARGE, addr);
		} else if (!strcmp(cmd, "bootloader") || !strcmp(cmd, "bl") ||
				!strcmp((char *)cmd, "fastboot") || !strcmp(cmd, "fb")) {
			__raw_writel(REBOOT_MODE_FASTBOOT, addr);
		} else if (!strcmp(cmd, "recovery")) {
			__raw_writel(REBOOT_MODE_RECOVERY, addr);
		}
	}
#endif

	/* Check by each SoC */
	soc_id = exynos_soc_info.product_id;
	revision = exynos_soc_info.revision;
	dev_info(exynos_reboot_dev, "SOC ID %X. Revision: %x\n", soc_id, revision);
	switch(soc_id) {
	case EXYNOS9810_SOC_ID:

		if (revision < EXYNOS_MAIN_REV_1) {
			dev_emerg(exynos_reboot_dev,
				"%s: Exynos SoC reset right now with fake watchdog\n",
				__func__);

			while (1)
				wfi();
		}
		break;
	default:
		break;
	}

#ifndef CONFIG_SOC_EXYNOS9610
	/* Clear RST_STAT */
	exynos_pmu_write(RST_STAT, 0);
#endif
	flush_cache_all();
	/* Do S/W Reset */
	dev_emerg(exynos_reboot_dev, "%s: Exynos SoC reset right now\n", __func__);
	exynos_pmu_write(SWRESET, SWRESET_TRIGGER);
	while (1)
		wfi();
}

static int __init exynos_reboot_setup(struct device_node *np)
{
	int err = 0;
	u32 id;

	if (!of_property_read_u32(np, "pmu_base", &id)) {
		exynos_pmu_base = ioremap(id, SZ_16K);
		if (!exynos_pmu_base) {
			pr_err("%s: failed to map to exynos-pmu-base address 0x%x\n",
				__func__, id);
			err = -ENOMEM;
		}
	}

	of_node_put(np);

	exynos_reboot_dev = create_empty_device();
	if (!exynos_reboot_dev) {
		panic("[Exynos Reboot] : fail to register empty device\n");
	} else {
		dev_set_socdata(exynos_reboot_dev, "Exynos", "Reboot");
		dev_info(exynos_reboot_dev, "Success to register arm_pm_restart\n");
	}

	return err;
}

static const struct of_device_id reboot_of_match[] __initconst = {
	{ .compatible = "exynos,reboot", .data = exynos_reboot_setup},
	{},
};

typedef int (*reboot_initcall_t)(const struct device_node *);
static int __init exynos_reboot_init(void)
{
	struct device_node *np;
	const struct of_device_id *matched_np;
	reboot_initcall_t init_fn;

	np = of_find_matching_node_and_match(NULL, reboot_of_match, &matched_np);
	if (!np)
		return -ENODEV;

	arm_pm_restart = exynos_reboot;
#if !defined(CONFIG_SEC_REBOOT)
	pm_power_off = exynos_power_off;
#endif
	init_fn = (reboot_initcall_t)matched_np->data;

	return init_fn(np);
}
subsys_initcall(exynos_reboot_init);
