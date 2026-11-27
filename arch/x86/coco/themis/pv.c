// SPDX-License-Identifier: GPL-2.0
/* Themis parent-child PV v1. Wire layout: themis-abi/src/pv{,/descriptor}.rs. */
#include <linux/atomic.h>
#include <linux/ctype.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/ioremap.h>
#include <linux/irqflags.h>
#include <linux/log2.h>
#include <linux/mm.h>
#include <linux/memblock.h>
#include <linux/nmi.h>
#include <linux/overflow.h>
#include <linux/string.h>
#include <linux/swiotlb.h>
#include <linux/themis_abi.h>
#include <linux/unaligned.h>

#include <asm/coco.h>
#include <asm/cpuid/api.h>
#include <asm/e820/api.h>
#include <asm/fixmap.h>
#include <asm/io_apic.h>
#include <asm/themis_hcall.h>
#include <asm/themis_platform.h>
#include <asm/x86_init.h>

#define PV_MAX_GPA_BITS		48
#define PV_MAX_ATTEST_SIZE	SZ_1M
#define PV_IOAPIC_INDEX		0
#define ATTEST_NO_HANDLE		U64_MAX

struct pv_record {
	u64 sequence;
	u64 words[PV_RECORD_WORDS];
};

struct pv_slot {
	u64 sequence;
	atomic_t busy;
};

static struct pv_slot slots[PV_MAX_VPS];
static u64 generation[2] __ro_after_init;
static u64 doorbell __ro_after_init;
static u32 channel_id __ro_after_init;
static u32 num_vps __ro_after_init;
static u8 descriptor[PAGE_SIZE] __initdata;
/* Doorbell discovery precedes the early console and memblock allocation. */
static u8 attestation[PV_MAX_ATTEST_SIZE] __initdata;
static bool pio_enabled __ro_after_init;
static phys_addr_t dma_start __initdata;
static size_t dma_size __initdata;

static u32 __init d32(unsigned int off)
{
	return get_unaligned_le32(descriptor + off);
}

static u64 __init d64(unsigned int off)
{
	return get_unaligned_le64(descriptor + off);
}

struct pv_range {
	u64 start, end;
};

static bool __init pv_add_range(struct pv_range *ranges, unsigned int count,
			    u64 start, u64 size, u64 limit)
{
	u64 end;
	unsigned int i;

	if (!size || !IS_ALIGNED(start | size, PAGE_SIZE) ||
	    check_add_overflow(start, size, &end) || end > limit)
		return false;
	for (i = 0; i < count; i++)
		if (start < ranges[i].end && ranges[i].start < end)
			return false;
	ranges[count] = (struct pv_range) { start, end };
	return true;
}

static bool __init valid_id(unsigned int off)
{
	unsigned int i, len = strnlen(descriptor + off, PV_ID_SIZE);

	if (!len || len == PV_ID_SIZE ||
	    memchr_inv(descriptor + off + len, 0, PV_ID_SIZE - len))
		return false;
	for (i = 0; i < len; i++) {
		u8 c = descriptor[off + i];

		if (!isascii(c) || !(isalnum(c) || c == '-' || c == '_'))
			return false;
	}
	return true;
}

static int __init parse_descriptor(u64 gpa, u64 limit)
{
	struct pv_range ranges[1 + PV_REGIONS];
	bool used[PV_REGIONS] = {};
	unsigned int nr = d32(PV_DESC_NUM_REGIONS);
	unsigned int nc = d32(PV_DESC_NUM_CHANNELS), i, j;
	u64 total = 0;
	int selected = -1;

	BUILD_BUG_ON(sizeof(struct pv_record) != PV_RECORD_SIZE);
	if (d64(PV_DESC_MAGIC) != PV_DESCRIPTOR_MAGIC ||
	    d32(PV_DESC_VERSION) != PV_DESCRIPTOR_VERSION ||
	    d32(PV_DESC_SIZE) != PAGE_SIZE || !d32(PV_DESC_NUM_VPS) ||
	    d32(PV_DESC_NUM_VPS) > PV_MAX_VPS ||
	    !nr || nr > PV_REGIONS || !nc || nc > PV_CHANNELS ||
	    !(d64(PV_DESC_GENERATION_LO) | d64(PV_DESC_GENERATION_HI)) ||
	    (d32(PV_DESC_FLAGS) & ~PV_FLAG_DEVICE_IO) ||
	    memchr_inv(descriptor + PV_DESC_RESERVED, 0,
		       PV_REGION_OFF - PV_DESC_RESERVED) ||
	    memchr_inv(descriptor + PV_REGION_OFF + nr * PV_REGION_SIZE, 0,
		       (PV_REGIONS - nr) * PV_REGION_SIZE) ||
	    memchr_inv(descriptor + PV_CHANNEL_OFF + nc * PV_CHANNEL_SIZE, 0,
		       PAGE_SIZE - PV_CHANNEL_OFF - nc * PV_CHANNEL_SIZE) ||
	    !pv_add_range(ranges, 0, gpa, PAGE_SIZE, limit))
		return -EINVAL;
	for (i = 0; i < nr; i++) {
		unsigned int off = PV_REGION_OFF + i * PV_REGION_SIZE;

		if (!valid_id(off) || d64(off + PV_REGION_RIGHTS) != PV_RIGHTS_RW ||
		    d64(off + PV_REGION_RESERVED) ||
		    check_add_overflow(total, d64(off + PV_REGION_LENGTH), &total) ||
		    total > PV_MAX_BACKING_SIZE ||
		    !pv_add_range(ranges, 1 + i, d64(off + PV_REGION_GPA),
				  d64(off + PV_REGION_LENGTH), limit))
			return -EINVAL;
		for (j = 0; j < i; j++)
			if (!memcmp(descriptor + off,
				    descriptor + PV_REGION_OFF + j * PV_REGION_SIZE,
				    PV_ID_SIZE))
				return -EINVAL;
	}
	for (i = 0; i < nc; i++) {
		unsigned int off = PV_CHANNEL_OFF + i * PV_CHANNEL_SIZE;
		u32 control = d32(off + PV_CHANNEL_CONTROL);
		u32 io = d32(off + PV_CHANNEL_IO);
		u64 services = d64(off + PV_CHANNEL_SERVICES);

		if (!valid_id(off) || control >= nr || io >= nr || control == io ||
		    used[control] || used[io] ||
		    d32(off + PV_CHANNEL_NUM_VPS) != d32(PV_DESC_NUM_VPS) ||
		    d32(off + PV_CHANNEL_VERSION) != PV_VERSION ||
		    !services || (services & ~PV_KNOWN_SERVICES) ||
		    !d64(off + PV_CHANNEL_PORT) ||
		    memchr_inv(descriptor + off + PV_CHANNEL_RESERVED, 0,
			       PV_CHANNEL_SIZE - PV_CHANNEL_RESERVED) ||
		    d64(PV_REGION_OFF + control * PV_REGION_SIZE + PV_REGION_LENGTH) !=
		    (u64)d32(PV_DESC_NUM_VPS) * PAGE_SIZE ||
		    d64(PV_REGION_OFF + io * PV_REGION_SIZE + PV_REGION_LENGTH) >
		    PV_MAX_IO_SIZE)
			return -EINVAL;
		used[control] = used[io] = true;
		for (j = 0; j < i; j++) {
			unsigned int other = PV_CHANNEL_OFF + j * PV_CHANNEL_SIZE;

			if (!memcmp(descriptor + off,
				    descriptor + other, PV_ID_SIZE) ||
			    (d64(off + PV_CHANNEL_RECIPIENT) ==
			     d64(other + PV_CHANNEL_RECIPIENT) &&
			     d64(off + PV_CHANNEL_PORT) == d64(other + PV_CHANNEL_PORT)))
				return -EINVAL;
		}
		if (services & PV_SERVICE_PLATFORM_BIT) {
			if (selected >= 0 || !(services & PV_SERVICE_CONTROL_BIT))
				return -EINVAL;
			selected = i;
		}
	}
	for (i = 0; i < nr; i++)
		if (!used[i])
			return -EINVAL;
	return selected < 0 ? -ENODEV : selected;
}

static void __init attest_ring_read(u64 gpa, u32 capacity, u32 cursor,
				   void *buffer, size_t size)
{
	u8 *dst = buffer;

	while (size) {
		u32 off = cursor & (capacity - 1);
		size_t len = min_t(size_t, size, PAGE_SIZE - offset_in_page(off));
		void *page = early_memremap(gpa + (off & PAGE_MASK), PAGE_SIZE);

		if (!page)
			panic("Themis PV: cannot map attestation ring");
		memcpy(dst, page + offset_in_page(off), len);
		early_memunmap(page, PAGE_SIZE);
		dst += len;
		size -= len;
		cursor += len;
	}
}

static u64 __init discover_doorbell(u64 recipient, u64 port, u64 limit)
{
	u64 gpa, total = 0, expected = 0, wrote, offset = 0, entries;
	u64 handle = ATTEST_NO_HANDLE;
	u32 eax, ebx, ecx, edx, pages, rx_off, rx_pages, capacity, head, tail, count, i;
	u8 *header, *report = attestation;

	cpuid_count(DOMCOMM_LEAF, 0, &eax, &ebx, &ecx, &edx);
	gpa = eax | ((u64)ebx << BITS_PER_TYPE(u32));
	pages = ecx;
	if (!gpa || !IS_ALIGNED(gpa, PAGE_SIZE) || !pages ||
	    gpa >= limit || (u64)pages * PAGE_SIZE > limit - gpa)
		panic("Themis PV: invalid attestation locator");
	header = early_memremap(gpa, PAGE_SIZE);
	if (!header)
		panic("Themis PV: cannot map attestation header");
	rx_off = get_unaligned_le32(header + DOMCOMM_RX_PAGE_OFFSET);
	rx_pages = get_unaligned_le32(header + DOMCOMM_RX_PAGE_COUNT);
	if (get_unaligned_le32(header) != DOMCOMM_MAGIC ||
	    get_unaligned_le16(header + DOMCOMM_VERSION) != DOMCOMM_VERSION_MAJOR ||
	    get_unaligned_le32(header + DOMCOMM_TOTAL_PAGES) != pages ||
	    !rx_off || rx_off >= pages || !rx_pages || rx_pages > pages - rx_off ||
	    (u64)rx_pages * PAGE_SIZE > U32_MAX)
		panic("Themis PV: invalid attestation ring");
	capacity = rounddown_pow_of_two((u64)rx_pages * PAGE_SIZE);
	tail = READ_ONCE(*(u32 *)(header + DOMCOMM_RX_TAIL));
	/* Pair with the producer's release publication of the RX head. */
	if (smp_load_acquire((u32 *)(header + DOMCOMM_RX_HEAD)) != tail)
		panic("Themis PV: unexpected message before attestation");
	do {
		u8 message[DOMCOMM_MSG_HDR_SIZE];
		u32 type, size, available;
		long ret = themis_attest_self(offset, &total, &wrote);

		if (ret || !total || total > PV_MAX_ATTEST_SIZE || !wrote ||
		    wrote > DOMCOMM_MAX_PAYLOAD ||
		    (expected && total != expected) || wrote > total - offset)
			panic("Themis PV: invalid attestation response (%ld)", ret);
		expected = total;
		/* Observe the complete message before reading the ring payload. */
		head = smp_load_acquire((u32 *)(header + DOMCOMM_RX_HEAD));
		available = head - tail;
		if (available < sizeof(message) || available > capacity)
			panic("Themis PV: truncated attestation message");
		attest_ring_read(gpa + (u64)rx_off * PAGE_SIZE, capacity, tail,
				 message, sizeof(message));
		type = get_unaligned_le32(message + DOMCOMM_MSG_TYPE);
		size = get_unaligned_le32(message + DOMCOMM_MSG_SIZE);
		if (type != DOMCOMM_MSG_ATTEST ||
		    size != wrote + sizeof(message) || size > available)
			panic("Themis PV: unexpected attestation message");
		attest_ring_read(gpa + (u64)rx_off * PAGE_SIZE, capacity,
				 tail + sizeof(message), report + offset, wrote);
		tail += size;
		/* Release consumed ring storage before the producer can reuse it. */
		smp_store_release((u32 *)(header + DOMCOMM_RX_TAIL), tail);
		offset += wrote;
	} while (offset < total);
	early_memunmap(header, PAGE_SIZE);

	if (total < ATTEST_HEADER_SIZE ||
	    !(get_unaligned_le32(report + ATTEST_FLAGS) & DOMCOMM_ATTEST_F_DOORBELLS) ||
	    (get_unaligned_le32(report + ATTEST_FLAGS) &
	     DOMCOMM_ATTEST_F_RETIRED_NOTIFICATIONS) ||
	    get_unaligned_le64(report + ATTEST_DOMAIN_ID) == recipient)
		panic("Themis PV: missing doorbell authority");
	entries = ATTEST_HEADER_SIZE +
		  (u64)get_unaligned_le32(report + ATTEST_NUM_MEM_CAPS) * ATTEST_MEM_CAP_SIZE +
		  (u64)get_unaligned_le32(report + ATTEST_NUM_DOM_CAPS) * ATTEST_DOM_CAP_SIZE +
		  (u64)get_unaligned_le32(report + ATTEST_NUM_PA_ENTRIES) * ATTEST_PA_MAP_SIZE;
	if (entries > total)
		panic("Themis PV: truncated doorbell inventory");
	count = get_unaligned_le32(report + ATTEST_NUM_DOORBELLS);
	if ((u64)count * ATTEST_DOORBELL_SIZE > total - entries)
		panic("Themis PV: truncated doorbell entries");
	for (i = 0; i < count; i++) {
		const u8 *entry = report + entries + (u64)i * ATTEST_DOORBELL_SIZE;
		u64 held = get_unaligned_le64(entry + ATTEST_DOORBELL_HANDLE);
		u8 kind = entry[ATTEST_DOORBELL_KIND];

		if (!get_unaligned_le64(entry + ATTEST_DOORBELL_PORT) ||
		    kind > THEMIS_DOORBELL_ASYNC ||
		    (kind == THEMIS_DOORBELL_SYNC &&
		     get_unaligned_le64(entry + ATTEST_DOORBELL_VP)) ||
		    memchr_inv(entry + ATTEST_DOORBELL_RESERVED, 0,
			       ATTEST_DOORBELL_SIZE - ATTEST_DOORBELL_RESERVED))
			panic("Themis PV: malformed doorbell entry");
		if (get_unaligned_le64(entry + ATTEST_DOORBELL_RECIPIENT) != recipient ||
		    get_unaligned_le64(entry + ATTEST_DOORBELL_PORT) != port ||
		    held == ATTEST_NO_HANDLE)
			continue;
		if (handle != ATTEST_NO_HANDLE || kind != THEMIS_DOORBELL_SYNC)
			panic("Themis PV: ambiguous or asynchronous platform doorbell");
		handle = held;
	}
	if (handle == ATTEST_NO_HANDLE)
		panic("Themis PV: platform doorbell not held");
	return handle;
}

static u64 pv_call(u32 service, u32 opcode, u64 arg0, u64 arg1, u64 arg2)
{
	struct pv_record *request, *completion;
	struct pv_slot *slot;
	unsigned long flags;
	u64 words[PV_RECORD_WORDS] = {}, sequence, result;
	u32 vp, ebx, ecx, edx;
	unsigned int i;

	/* No waiting for a slot: an NMI or nested call must never deadlock. */
	if (in_nmi())
		panic("Themis PV: request from NMI");
	local_irq_save(flags);
	cpuid_count(PV_LEAF, PV_CPUID_CURRENT_VP, &vp, &ebx, &ecx, &edx);
	if (edx != PV_CPUID_VP_VALID || ebx || ecx || vp >= num_vps)
		panic("Themis PV: invalid current VP %u", vp);
	slot = &slots[vp];
	if (atomic_cmpxchg(&slot->busy, 0, 1) || slot->sequence == U64_MAX)
		panic("Themis PV: nested or exhausted VP %u request", vp);
	sequence = ++slot->sequence;
	request = (void *)__fix_to_virt(FIX_THEMIS_PV_BASE + vp);
	completion = request + 1;
	words[PV_WORD_GENERATION_LO] = generation[0];
	words[PV_WORD_GENERATION_HI] = generation[1];
	words[PV_WORD_IDENTITY] = channel_id | ((u64)vp << PV_RECORD_FIELD_BITS);
	words[PV_WORD_OPERATION] = service | ((u64)opcode << PV_RECORD_FIELD_BITS);
	words[PV_WORD_ARG0] = arg0;
	words[PV_WORD_ARG1] = arg1;
	words[PV_WORD_ARG2] = arg2;
	for (i = 0; i < ARRAY_SIZE(words); i++)
		WRITE_ONCE(request->words[i], words[i]);
	/* Publish payload before the Rust server observes the new sequence. */
	smp_store_release(&request->sequence, sequence);
	if (themis_notify(doorbell, PV_DOORBELL_VALUE))
		panic("Themis PV: notification failed on VP %u", vp);
	/* Pair with the server's release publication of the completion. */
	if (smp_load_acquire(&completion->sequence) != sequence)
		panic("Themis PV: missing completion on VP %u sequence %llu", vp, sequence);
	for (i = 0; i < ARRAY_SIZE(words); i++)
		words[i] = READ_ONCE(completion->words[i]);
	/* Snapshot the payload before rechecking the publication sequence. */
	smp_rmb();
	if (READ_ONCE(completion->sequence) != sequence ||
	    words[PV_WORD_GENERATION_LO] != generation[0] ||
	    words[PV_WORD_GENERATION_HI] != generation[1] ||
	    words[PV_WORD_IDENTITY] != (channel_id | ((u64)vp << PV_RECORD_FIELD_BITS)) ||
	    words[PV_WORD_OPERATION] != (service | ((u64)opcode << PV_RECORD_FIELD_BITS)) ||
	    words[PV_WORD_DEVICE_STATUS] != PV_STATUS_SUCCESS ||
	    memchr_inv(words + PV_WORD_RESERVED, 0,
		       (PV_RECORD_WORDS - PV_WORD_RESERVED) * sizeof(u64)))
		panic("Themis PV: invalid completion on VP %u", vp);
	result = words[PV_WORD_VALUE0];
	if (service == PV_SERVICE_CONTROL &&
	    (result != PV_VERSION || !(words[PV_WORD_VALUE1] & PV_SERVICE_PLATFORM_BIT)))
		panic("Themis PV: platform negotiation failed");
	if (service == PV_SERVICE_PLATFORM &&
	    memchr_inv(words + PV_WORD_VALUE1, 0,
		       (PV_WORD_RESERVED - PV_WORD_VALUE1) * sizeof(u64)))
		panic("Themis PV: unexpected platform completion values");
	atomic_set_release(&slot->busy, 0);
	local_irq_restore(flags);
	return result;
}

bool themis_pv_io_enabled(void)
{
	return pio_enabled;
}
EXPORT_SYMBOL_GPL(themis_pv_io_enabled);

u32 themis_pv_pio_read(u16 port, unsigned int width)
{
	u64 value;

	if (!pio_enabled ||
	    (width != sizeof(u8) && width != sizeof(u16) && width != sizeof(u32)) ||
	    (u32)port + width > U16_MAX + 1U)
		panic("Themis PV: invalid PIO read");
	value = pv_call(PV_SERVICE_PLATFORM, PV_PIO_READ, port, width, 0);
	if (value >> (width * BITS_PER_BYTE))
		panic("Themis PV: oversized PIO read result");
	return value;
}
EXPORT_SYMBOL_GPL(themis_pv_pio_read);

void themis_pv_pio_write(u16 port, unsigned int width, u32 value)
{
	if (!pio_enabled ||
	    (width != sizeof(u8) && width != sizeof(u16) && width != sizeof(u32)) ||
	    (u32)port + width > U16_MAX + 1U || (u64)value >> (width * BITS_PER_BYTE))
		panic("Themis PV: invalid PIO write");
	if (pv_call(PV_SERVICE_PLATFORM, PV_PIO_WRITE, port, width, value))
		panic("Themis PV: unexpected PIO write result");
}
EXPORT_SYMBOL_GPL(themis_pv_pio_write);

static void check_mmio(u64 address, unsigned int width)
{
	if (!pio_enabled ||
	    (width != sizeof(u8) && width != sizeof(u16) &&
	     width != sizeof(u32) && width != sizeof(u64)) ||
	    address > U64_MAX - width)
		panic("Themis PV: invalid MMIO transaction");
}

static u64 themis_pv_mmio_read(u64 address, unsigned int width)
{
	u64 value;

	check_mmio(address, width);
	value = pv_call(PV_SERVICE_PLATFORM, PV_MMIO_READ, address, width, 0);
	if (width != sizeof(u64) && value >> (width * BITS_PER_BYTE))
		panic("Themis PV: oversized MMIO read result");
	return value;
}

static void themis_pv_mmio_write(u64 address, unsigned int width, u64 value)
{
	check_mmio(address, width);
	if ((width != sizeof(u64) && value >> (width * BITS_PER_BYTE)) ||
	    pv_call(PV_SERVICE_PLATFORM, PV_MMIO_WRITE, address, width, value))
		panic("Themis PV: invalid MMIO write completion");
}

static u64 iomem_gpa(const volatile void __iomem *address, unsigned int width)
{
	unsigned long virtual = (unsigned long)address, mask;
	unsigned int level;
	pte_t *pte;
	u64 gpa;

	if (!is_ioremap_addr((const void __force *)address) ||
	    offset_in_page(virtual) + width > PAGE_SIZE)
		panic("Themis PV: invalid I/O mapping");
	pte = lookup_address(virtual, &level);
	if (!pte || !pte_present(*pte) ||
	    (level != PG_LEVEL_4K && level != PG_LEVEL_2M && level != PG_LEVEL_1G))
		panic("Themis PV: missing I/O mapping");
	mask = page_level_mask(level);
	gpa = cc_mkenc((pte_val(*pte) & PTE_PFN_MASK & mask) | (virtual & ~mask));
	return gpa;
}

u64 themis_pv_iomem_read(const volatile void __iomem *address, unsigned int width)
{
	return themis_pv_mmio_read(iomem_gpa(address, width), width);
}
EXPORT_SYMBOL_GPL(themis_pv_iomem_read);

void themis_pv_iomem_write(volatile void __iomem *address, unsigned int width, u64 value)
{
	themis_pv_mmio_write(iomem_gpa(address, width), width, value);
}
EXPORT_SYMBOL_GPL(themis_pv_iomem_write);

static bool device_mmio(u64 address, unsigned int width)
{
	u64 end;

	if (!pio_enabled)
		return false;
	check_mmio(address, width);
	end = address + width;
	/* AML RAM fields and firmware data stay local, unlike device registers. */
	if (address < ISA_END_ADDRESS ||
	    e820__mapped_any(address, end, E820_TYPE_RAM) ||
	    e820__mapped_any(address, end, E820_TYPE_ACPI) ||
	    e820__mapped_any(address, end, E820_TYPE_NVS) ||
	    e820__mapped_any(address, end, E820_TYPE_PMEM) ||
	    e820__mapped_any(address, end, E820_TYPE_PRAM) ||
	    e820__mapped_any(address, end, E820_TYPE_SOFT_RESERVED) ||
	    region_intersects(address, width, IORESOURCE_SYSTEM_RAM,
			      IORES_DESC_NONE) != REGION_DISJOINT)
		return false;
	return true;
}

bool themis_pv_iomem(const volatile void __iomem *address)
{
	return pio_enabled && is_ioremap_addr((const void __force *)address) &&
	       device_mmio(iomem_gpa(address, 1), 1);
}
EXPORT_SYMBOL_GPL(themis_pv_iomem);

void themis_pv_ipi_write(u64 icr)
{
	if (!pio_enabled || pv_call(PV_SERVICE_PLATFORM, PV_IPI_WRITE, icr, 0, 0))
		panic("Themis PV: invalid IPI completion");
}
EXPORT_SYMBOL_GPL(themis_pv_ipi_write);

void themis_pv_tsc_deadline(u64 deadline)
{
	if (!pio_enabled || pv_call(PV_SERVICE_PLATFORM, PV_TSC_DEADLINE, deadline, 0, 0))
		panic("Themis PV: invalid TSC deadline completion");
}
EXPORT_SYMBOL_GPL(themis_pv_tsc_deadline);

void themis_pv_timer_config(u32 lvt)
{
	if (!pio_enabled || pv_call(PV_SERVICE_PLATFORM, PV_TIMER_CONFIG, lvt, 0, 0))
		panic("Themis PV: invalid timer configuration completion");
}

#ifdef CONFIG_X86_IO_APIC
static void check_ioapic(unsigned int apic)
{
	if (apic != PV_IOAPIC_INDEX || mpc_ioapic_addr(apic) != PV_IOAPIC_BASE)
		panic("Themis PV: unsupported IOAPIC %u", apic);
}

static unsigned int pv_ioapic_read(unsigned int apic, unsigned int reg)
{
	check_ioapic(apic);
	return pv_call(PV_SERVICE_PLATFORM, PV_IOAPIC_READ, reg, 0, 0);
}

static void pv_ioapic_write(unsigned int apic, unsigned int reg, unsigned int value)
{
	check_ioapic(apic);
	pv_call(PV_SERVICE_PLATFORM, PV_IOAPIC_WRITE, reg, value, 0);
}

static void pv_ioapic_eoi(unsigned int apic, unsigned int vector)
{
	check_ioapic(apic);
	pv_call(PV_SERVICE_PLATFORM, PV_IOAPIC_EOI, vector, 0, 0);
}

static void pv_ioapic_sync(unsigned int apic)
{
	check_ioapic(apic);
	pv_call(PV_SERVICE_PLATFORM, PV_IOAPIC_SYNC, 0, 0, 0);
}
#endif

void __init themis_pv_init(void)
{
	void *mapping;
	u64 gpa, limit, control;
	u32 eax, ebx, ecx, edx;
	unsigned int off, i;
	int selected;

	if (!themis_on_themis())
		return;
	cpuid_count(PV_LEAF, 0, &eax, &ebx, &ecx, &edx);
	if (!(eax | ebx | ecx | edx)) {
		if (cc_vendor == CC_VENDOR_THEMIS)
			panic("Themis PV: confidential guest requires shared platform service");
		return;
	}
	if (!themis_has_feature(THEMIS_FEATURE_CAPABILITY_DOORBELLS))
		panic("Themis PV: capability doorbells unavailable");
	gpa = eax | ((u64)ebx << BITS_PER_TYPE(u32));
	limit = BIT_ULL(min_t(u8, boot_cpu_data.x86_phys_bits, PV_MAX_GPA_BITS));
	if (cc_vendor == CC_VENDOR_THEMIS)
		limit = min(limit, cc_get_mask());
	if (ecx != PAGE_SIZE || edx != PV_DESCRIPTOR_VERSION || !IS_ALIGNED(gpa, PAGE_SIZE) ||
	    gpa > limit - PAGE_SIZE)
		panic("Themis PV: invalid descriptor locator");
	mapping = early_memremap(gpa, PAGE_SIZE);
	if (!mapping)
		panic("Themis PV: cannot map descriptor");
	memcpy(descriptor, mapping, PAGE_SIZE);
	early_memunmap(mapping, PAGE_SIZE);
	selected = parse_descriptor(gpa, limit);
	if (selected == -ENODEV && cc_vendor != CC_VENDOR_THEMIS)
		return;
	if (selected < 0)
		panic("Themis PV: invalid bootstrap descriptor");
	if (cc_vendor == CC_VENDOR_THEMIS && !(d32(PV_DESC_FLAGS) & PV_FLAG_DEVICE_IO))
		panic("Themis PV: confidential guest requires PV device transport");
	off = PV_CHANNEL_OFF + selected * PV_CHANNEL_SIZE;
	channel_id = selected;
	num_vps = d32(PV_DESC_NUM_VPS);
	generation[0] = d64(PV_DESC_GENERATION_LO);
	generation[1] = d64(PV_DESC_GENERATION_HI);
	doorbell = discover_doorbell(d64(off + PV_CHANNEL_RECIPIENT),
				    d64(off + PV_CHANNEL_PORT), limit);
	control = d64(PV_REGION_OFF + d32(off + PV_CHANNEL_CONTROL) * PV_REGION_SIZE +
		      PV_REGION_GPA);
	for (i = 0; i < num_vps; i++)
		__set_fixmap(FIX_THEMIS_PV_BASE + i, cc_mkdec(control + i * PAGE_SIZE),
			     PAGE_KERNEL);
	pv_call(PV_SERVICE_CONTROL, PV_NEGOTIATE, 0, 0, 0);
	pio_enabled = d32(PV_DESC_FLAGS) & PV_FLAG_DEVICE_IO;
	if (pio_enabled) {
		unsigned int io = PV_REGION_OFF + d32(off + PV_CHANNEL_IO) * PV_REGION_SIZE;

		dma_start = d64(io + PV_REGION_GPA);
		dma_size = d64(io + PV_REGION_LENGTH);
	}
#ifdef CONFIG_X86_IO_APIC
	if (pio_enabled) {
		x86_apic_ops.io_apic_read = pv_ioapic_read;
		x86_apic_ops.io_apic_write = pv_ioapic_write;
		x86_apic_ops.io_apic_eoi = pv_ioapic_eoi;
		x86_apic_ops.io_apic_sync = pv_ioapic_sync;
	}
#endif
	pr_info("Themis PV: platform channel %u ready, %u VP slots, control=%#llx, shared PIO=%u\n",
		channel_id, num_vps, control, pio_enabled);
}

void __init themis_pv_reserve_dma(void)
{
	if (!pio_enabled)
		return;
	if (!IS_ALIGNED(dma_size, IO_TLB_SEGSIZE * IO_TLB_SIZE) ||
	    e820__mapped_any(dma_start, dma_start + dma_size, E820_TYPE_RAM))
		panic("Themis PV: invalid shared DMA arena");
	if (memblock_reserve(dma_start, dma_size))
		panic("Themis PV: cannot reserve shared DMA arena");
	e820__range_add(dma_start, dma_size, E820_TYPE_RAM);
	e820__update_table(e820_table);
	pr_info("Themis PV: reserved shared DMA arena at %pa, size %zu\n",
		&dma_start, dma_size);
}

bool __init themis_pv_init_dma(void)
{
	if (!pio_enabled)
		return false;
	if (!memblock_is_region_memory(dma_start, dma_size) ||
	    swiotlb_init_reserved(dma_start, dma_size))
		panic("Themis PV: cannot initialize shared DMA pool");
	return true;
}
