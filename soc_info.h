/*
 * Copyright (C) 2015  Siarhei Siamashka <siarhei.siamashka@gmail.com>
 * Copyright (C) 2016  Bernhard Nortmann <bernhard.nortmann@web.de>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */
#ifndef _SUNXI_TOOLS_SOC_INFO_H
#define _SUNXI_TOOLS_SOC_INFO_H

#include <stdbool.h>
#include <stdint.h>

/* SoC version information, as retrieved by the FEL protocol */
struct aw_fel_version {
	char signature[8];
	uint32_t soc_id;	/* 0x00162300 */
	uint32_t unknown_0a;	/* 1 */
	uint16_t protocol;	/* 1 */
	uint8_t  unknown_12;	/* 0x44 */
	uint8_t  unknown_13;	/* 0x08 */
	uint32_t scratchpad;	/* 0x7e00 */
	uint32_t pad[2];	/* unused */
} __attribute__((packed));

/*
 * Buffer for a SoC name string. We want at least 6 + 1 characters, to store
 * the hexadecimal ID "0xABCD" for unknown SoCs, plus the terminating NUL.
 */
typedef char soc_name_t[8];

/*
 * The 'sram_swap_buffers' structure is used to describe information about
 * pairwise memory regions in SRAM, the content of which needs to be exchanged
 * before calling the U-Boot SPL code and then exchanged again before returning
 * control back to the FEL code from the BROM.
 */
typedef struct {
	uint32_t buf1; /* BROM buffer */
	uint32_t buf2; /* backup storage location */
	uint32_t size; /* buffer size */
} sram_swap_buffers;

/*
 * Contains information on the watchdog peripheral, to enable reset
 */
typedef struct {
	/* Register that needs to be written to */
	uint32_t reg_mode;
	/* Value to write to trigger a reset */
	uint32_t reg_mode_value;
} watchdog_info;

/*
 * sunxi sid sections
 */
typedef struct {
	const char	*name;
	uint32_t	offset;
	uint32_t	size_bits;
} sid_section;

typedef enum {
	FEL_RX_DMA_IRQ_NONE,
	FEL_RX_DMA_IRQ_GICV2,
	FEL_RX_DMA_IRQ_GICV3,
} fel_rx_dma_irq_type;

typedef struct {
	uint32_t           thunk_addr;
	uint32_t           l1_tt_addr;
	uint32_t           l2_tt_addr;
	uint32_t           brom_hook_addr;
	uint32_t           brom_hook_shadow_addr;
	uint32_t           dma_max_len;
	fel_rx_dma_irq_type irq_type;
	uint32_t           gicc_base;    /* GICv2 CPU interface base */
	uint32_t           gicd_base;    /* GIC distributor base */
	uint32_t           gic_irq_id;   /* GIC INTID, not raw SPI number */
} fel_rx_dma_info;

#define SID_SECTION(_name, _offset, _size_bits) {	\
	.name = _name,					\
	.offset = _offset,				\
	.size_bits = _size_bits,			\
}

enum secure_boot_workaround {
	SECURE_BOOT_NONE = 0,
	SECURE_BOOT_SMC,	/* A simple 'smc #0' does the trick. */
	SECURE_BOOT_MONITOR_H6, /* SMC returns in monitor mode, needs fixing. */
};

#define BIT(x)		(1U << (x))

enum soc_flags {
	NEEDS_L2EN		= BIT(0),
	NEEDS_SID_FIX		= BIT(1),
	NEEDS_ICACHE_FIX	= BIT(2),
	H6_STYLE_CLOCKS		= BIT(3),
	GPIO_NCAT2		= BIT(4),
};

#define FLAGS_NCAT2		(GPIO_NCAT2 | H6_STYLE_CLOCKS)

#define AW_CCM_BASE		0x01c20000
#define SUNXI_PIO_BASE		0x01c20800
#define A80_CCM_BASE		0x06000000
#define A80_PIO_BASE		0x06000800
#define H6_PIO_BASE		0x0300b000
#define H6_CCM_BASE		0x03001000
#define V853_PIO_BASE		0x02000000
#define R329_PIO_BASE		0x02000400
#define R329_CCM_BASE		0x02001000
#define SUN4I_SPI_BASE		0x01c05000
#define SUN6I_SPI_BASE		0x01c68000
#define H6_SPI_BASE		0x05010000
#define A523_SPI_BASE		0x04025000

#define SUNIV_GPC_SPI0		2
#define SUNXI_GPC_SPI0		3
#define SUN50I_GPC_SPI0		4

/*
 * Each SoC variant may have its own list of memory buffers to be exchanged
 * and the information about the placement of the thunk code, which handles
 * the transition of execution from the BROM FEL code to the U-Boot SPL and
 * back.
 *
 * Note: the entries in the 'swap_buffers' tables need to be sorted by 'buf1'
 * addresses. And the 'buf1' addresses are the BROM data buffers, while 'buf2'
 * addresses are the intended backup locations.
 *
 * Also for performance reasons, we optionally want to have MMU enabled with
 * optimal section attributes configured (the code from the BROM should use
 * I-cache, writing data to the DRAM area should use write combining). The
 * reason is that the BROM FEL protocol implementation moves data using the
 * CPU somewhere on the performance critical path when transferring data over
 * USB. The older SoC variants (A10/A13/A20/A31/A23) already have MMU enabled
 * and we only need to adjust section attributes. The BROM in newer SoC variants
 * (A33/A83T/H3) doesn't enable MMU any more, so we need to find some 16K of
 * spare space in SRAM to place the translation table there and specify it as
 * the 'mmu_tt_addr' field in the 'soc_sram_info' structure. The 'mmu_tt_addr'
 * address must be 16K aligned.
 *
 * If an SoC has the "secure boot" fuse burned, it will enter FEL mode in
 * non-secure state, so with the SCR.NS bit set. Since in this mode more of
 * the secure/non-secure state restrictions are actually observed, we suffer
 * from several restrictions:
 * - No access to the SID information (on earlier SoCs like H3/A64/H5).
 * - No access to secure SRAM (on earlier SoCs like H3/A64/H5).
 * - No access to the secure side of the GIC, so it can't be configured to
 *   be accessible from non-secure world.
 * - No RMR trigger on ARMv8 cores to bring the core into AArch64.
 * Depending on the SoC there are workarounds to bring us into secure state,
 * 'sec_boot_wa' selects one of the methods. Since most workarounds must
 * only be applied once, we need to first check if secure boot is enabled and
 * if the workaround has already been applied. 'sec_mem_addr' holds a SoC
 * specific address that can be used to determine the secure boot status.
 */
typedef struct {
	uint32_t           soc_id;       /* ID of the SoC */
	const char         *name;        /* human-readable SoC name string */
	uint32_t           spl_addr;     /* SPL load address */
	uint32_t           scratch_addr; /* A safe place to upload & run code */
	uint32_t           thunk_addr;   /* Address of the thunk code */
	uint32_t           thunk_size;   /* Maximal size of the thunk code */
	uint32_t           mmu_tt_addr;  /* MMU translation table address */
	uint32_t           sid_base;     /* base address for SID registers */
	uint32_t           sid_offset;   /* offset for SID_KEY[0-3], "root key" */
	const sid_section *sid_sections; /* sid memory maps */
	uint32_t           rvbar_reg;    /* MMIO address of RVBARADDR0_L register */
	uint32_t           rvbar_reg_alt;/* alternative MMIO address of RVBARADDR0_L register */
	uint32_t           ver_reg;      /* MMIO address of "Version Register" */
	uint32_t           usb_musb_base;/* base address of the USB OTG controller */
	uint32_t           fel_endpoint_state_ptr_addr; /* addr holding FEL state pointer */
	fel_rx_dma_info    fel_rx_dma;   /* BROM RX FIFO copy DMA patch */
	const watchdog_info *watchdog;   /* Used for reset */
	/* Use I$ workaround (disable I$ before first write to prevent stale thunk */
	enum secure_boot_workaround	sec_boot_wa;
	/* A secure-only memory address with non-zero content */
	uint32_t           sec_mem_addr;
	uint32_t           sram_size;	/* Usable contiguous SRAM at spl_addr */
	sram_swap_buffers *swap_buffers;
	uint32_t           gpio_base;
	uint32_t           ccu_base;
	uint32_t           spi_base;
	uint32_t           spi_pins;	/* PC offset for 4 pins, 1 byte each */
	uint8_t            spi_pinmux;
	uint32_t           flags;
} soc_info_t;


void get_soc_name_from_id(soc_name_t buffer, uint32_t soc_id);
soc_info_t *get_soc_info_from_id(uint32_t soc_id);
soc_info_t *get_soc_info_from_version(struct aw_fel_version *buf);
const soc_info_t *get_next_soc(const soc_info_t *prev);

#endif /* _SUNXI_TOOLS_SOC_INFO_H */
