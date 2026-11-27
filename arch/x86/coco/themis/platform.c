// SPDX-License-Identifier: GPL-2.0
/*
 * Themis capability hypervisor — paravirtualization detection.
 *
 * Probes CPUID leaf 0x40000000 for the "ThemisCapa" signature and, if
 * present, captures the feature bitmap from leaf 0x40000001.  Both
 * leaves are advertised on every Themis domain regardless of the
 * confidential-computing mode; CoCo-specific bits live separately in
 * arch/x86/coco/core.c.
 *
 * Callers query the result via themis_on_themis() and themis_has_feature().
 */

#include <linux/acpi.h>
#include <linux/cache.h>
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/types.h>

#include <acpi/acpi_io.h>
#include <asm/apic.h>
#include <asm/coco.h>
#include <asm/cpuid/api.h>
#include <asm/hypervisor.h>
#include <asm/themis_platform.h>
#include <asm/x86_init.h>

static bool themis_present __ro_after_init;
static u32  themis_features __ro_after_init;

bool themis_on_themis(void)
{
	return themis_present;
}
EXPORT_SYMBOL_GPL(themis_on_themis);

u32 themis_feature_bits(void)
{
	return themis_features;
}
EXPORT_SYMBOL_GPL(themis_feature_bits);

static bool __init themis_x2apic_available(void)
{
	return themis_pv_io_enabled() &&
	       themis_has_feature(THEMIS_FEATURE_X2APIC_VIRT);
}

#ifdef CONFIG_X86_LOCAL_APIC
static void themis_apic_write(u32 reg, u32 value)
{
#ifdef CONFIG_X86_X2APIC
	if (x2apic_mode)
		native_apic_msr_write(reg, value);
	else
#endif
		native_apic_mem_write(reg, value);
	if (reg == APIC_LVTT)
		themis_pv_timer_config(value);
}
#endif

static void __init themis_init_platform(void)
{
	themis_pv_reserve_dma();
#ifdef CONFIG_X86_LOCAL_APIC
	if (themis_pv_io_enabled())
		apic_update_callback(write, themis_apic_write);
#endif
}

static u32 __init themis_detect(void)
{
	return themis_on_themis();
}

const struct hypervisor_x86 x86_hyper_themis __initconst = {
	.name = "Themis",
	.detect = themis_detect,
	.type = X86_HYPER_THEMIS,
	.init.init_platform = themis_init_platform,
	.init.x2apic_available = themis_x2apic_available,
	.ignore_nopv = true,
};

#ifdef CONFIG_ACPI
static acpi_status themis_acpi_memory(u32 function, acpi_physical_address address,
				    u32 width, u64 *value, void *handler_context,
				    void *region_context)
{
	void __iomem *mapping;
	acpi_status status = AE_OK;

	switch (width) {
	case 8:
	case 16:
	case 32:
	case 64:
		break;
	default:
		return AE_AML_OPERAND_VALUE;
	}
	if (function != ACPI_READ && function != ACPI_WRITE)
		return AE_BAD_PARAMETER;
	/* ACPI's mapper keeps RAM private instead of creating a shared ioremap. */
	mapping = acpi_os_map_iomem(address, width / 8);
	if (!mapping)
		return AE_NO_MEMORY;
	switch (function) {
	case ACPI_READ:
		*value = 0;
		if (acpi_os_read_iomem(mapping, value, width))
			status = AE_BAD_PARAMETER;
		break;
	case ACPI_WRITE:
		switch (width) {
		case 8:
			writeb(*value, mapping);
			break;
		case 16:
			writew(*value, mapping);
			break;
		case 32:
			writel(*value, mapping);
			break;
		case 64:
			writeq(*value, mapping);
			break;
		}
		break;
	}
	acpi_os_unmap_iomem(mapping, width / 8);
	return status;
}

static int __init themis_acpi_init(void)
{
	acpi_status status;

	if (!themis_pv_io_enabled() || acpi_disabled)
		return 0;
	/* Before acpi_load_tables() installs defaults and evaluates module AML. */
	status = acpi_install_address_space_handler(ACPI_ROOT_OBJECT,
			ACPI_ADR_SPACE_SYSTEM_MEMORY, themis_acpi_memory, NULL, NULL);
	if (ACPI_FAILURE(status))
		panic("Themis: cannot install ACPI memory handler: %s",
		      acpi_format_exception(status));
	pr_info("Themis: ACPI SystemMemory handler installed\n");
	return 0;
}
early_initcall(themis_acpi_init);
#endif

void __init themis_platform_init(void)
{
	u32 eax, ebx, ecx, edx;

	cpuid(THEMIS_CPUID_LEAF_BASE, &eax, &ebx, &ecx, &edx);
	if (ebx != THEMIS_SIG_BASE_EBX ||
	    ecx != THEMIS_SIG_BASE_ECX ||
	    edx != THEMIS_SIG_BASE_EDX)
		return;

	themis_present = true;

	cpuid(THEMIS_CPUID_LEAF_FEATURES, &eax, &ebx, &ecx, &edx);
	themis_features = eax;
	themis_coco_init();
	themis_pv_init();

	pr_info("Themis: capability hypervisor detected, features=%#x\n",
		themis_features);
}
