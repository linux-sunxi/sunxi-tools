/*
 * Copyright (C) 2012 Henrik Nordstrom <henrik@henriknordstrom.net>
 * Copyright (C) 2015 Siarhei Siamashka <siarhei.siamashka@gmail.com>
 * Copyright (C) 2016 Bernhard Nortmann <bernhard.nortmann@web.de>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

/**********************************************************************
 * USB library and helper functions for the FEL utility
 **********************************************************************/

#include "portable_endian.h"
#include "fel_lib.h"
#include <libusb.h>

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define USB_TIMEOUT	10000 /* 10 seconds */
#define USB_DISCONNECT_TIMEOUT	250 /* 250 milliseconds */
#define FEL_REENUM_TIMEOUT_MS	5000
#define FEL_REENUM_RETRY_MS	100

static bool fel_lib_initialized = false;

/* This is out 'private' data type that will be part of a "FEL device" handle */
struct _felusb_handle {
	libusb_device_handle *handle;
	int endpoint_out, endpoint_in;
	bool iface_detached;
	bool icache_hacked;
	bool probing;
	uint64_t deadline; /* monotonic milliseconds; zero for no overall deadline */
};

/* a helper function to report libusb errors */
static void usb_error(int rc, const char *caption, int exitcode)
{
	if (caption)
		fprintf(stderr, "%s ", caption);

#if defined(LIBUSBX_API_VERSION) && (LIBUSBX_API_VERSION >= 0x01000102)
	fprintf(stderr, "ERROR %d: %s\n", rc, libusb_strerror(rc));
#else
	/* assume that libusb_strerror() is missing in the libusb API */
	fprintf(stderr, "ERROR %d\n", rc);
#endif

	if (exitcode != 0)
		exit(exitcode);
}

/*
 * AW_USB_MAX_BULK_SEND and the timeout constant USB_TIMEOUT are related.
 * Both need to be selected in a way that transferring the maximum chunk size
 * with (SoC-specific) slow transfer speed won't time out.
 *
 * The 512 KiB here are chosen based on the assumption that we want a 10 seconds
 * timeout, and "slow" transfers take place at approx. 64 KiB/sec - so we can
 * expect the maximum chunk being transmitted within 8 seconds or less.
 */
static const int AW_USB_MAX_BULK_SEND = 512 * 1024; /* 512 KiB per bulk request */

static uint64_t monotonic_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		perror("clock_gettime");
		exit(1);
	}
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool is_disconnect_error(int rc)
{
	return rc == LIBUSB_ERROR_IO || rc == LIBUSB_ERROR_NO_DEVICE ||
	       rc == LIBUSB_ERROR_NOT_FOUND || rc == LIBUSB_ERROR_TIMEOUT ||
	       rc == LIBUSB_ERROR_OVERFLOW || rc == LIBUSB_ERROR_PIPE;
}

static bool transfer_error(feldev_handle *dev, int rc, const char *where)
{
	if (!dev->usb->probing && !(dev->disconnected && is_disconnect_error(rc)))
		usb_error(rc, where, 2);
	return false;
}

/* Return bytes transferred, or zero on a recoverable probe/disconnect error. */
static int bulk_transfer(feldev_handle *dev, int ep, void *data, int length, bool exact)
{
	unsigned timeout = USB_TIMEOUT;
	int done;

	if (dev->usb->deadline) {
		uint64_t now = monotonic_ms();
		if (now >= dev->usb->deadline)
			return 0;
		uint64_t left = dev->usb->deadline - now;
		timeout = left < USB_DISCONNECT_TIMEOUT ? left : USB_DISCONNECT_TIMEOUT;
	}
	int rc = libusb_bulk_transfer(dev->usb->handle, ep, data, length, &done, timeout);
	if (rc)
		return transfer_error(dev, rc, "libusb_bulk_transfer()");
	/* The device can disconnect partway through an EXEC reply. */
	if (dev->disconnected && ep == dev->usb->endpoint_in && done < length)
		return 0;
	if (!done || ((exact || dev->usb->probing || dev->disconnected) && done != length))
		return transfer_error(dev, LIBUSB_ERROR_OTHER, "short USB transfer");
	return done;
}

static bool usb_bulk_send(feldev_handle *dev, int ep, const void *data,
			  size_t length, bool progress)
{
	/*
	 * With no progress notifications, we'll use the maximum chunk size.
	 * Otherwise, it's useful to lower the size (have more chunks) to get
	 * more frequent status updates. 128 KiB per request seem suitable.
	 * (Worst case of "slow" transfers -> one update every two seconds.)
	 */
	size_t max_chunk = progress ? 128 * 1024 : AW_USB_MAX_BULK_SEND;

	size_t chunk;
	int sent;
	while (length > 0) {
		chunk = length < max_chunk ? length : max_chunk;
		sent = bulk_transfer(dev, ep, (void *)data, chunk, false);
		if (!sent)
			return false;
		length -= sent;
		data += sent;

		if (progress)
			progress_update(sent); /* notification after each chunk */
	}
	return true;
}

static bool usb_bulk_recv(feldev_handle *dev, int ep, void *data,
			  int length)
{
	int recv;
	while (length > 0) {
		recv = bulk_transfer(dev, ep, data, length, false);
		if (!recv)
			return false;
		length -= recv;
		data += recv;
	}
	return true;
}

struct aw_usb_request {
	char signature[8];
	uint32_t length;
	uint32_t unknown1;	/* 0x0c000000 */
	uint16_t request;
	uint32_t length2;	/* Same as length */
	char     pad[10];
}  __attribute__((packed));

#define AW_USB_READ	0x11
#define AW_USB_WRITE	0x12

struct aw_fel_request {
	uint32_t request;
	uint32_t address;
	uint32_t length;
	uint32_t pad;
};

/* FEL request types */
#define AW_FEL_VERSION	0x001
#define AW_FEL_1_WRITE	0x101
#define AW_FEL_1_EXEC	0x102
#define AW_FEL_1_READ	0x103

static bool aw_send_usb_request(feldev_handle *dev, int type, int length)
{
	struct aw_usb_request req = {
		.signature = "AWUC",
		.request = htole16(type),
		.length = htole32(length),
		.unknown1 = htole32(0x0c000000)
	};
	req.length2 = req.length;
	return bulk_transfer(dev, dev->usb->endpoint_out, &req, sizeof(req), true) != 0;
}

static bool aw_read_usb_response(feldev_handle *dev)
{
	char buf[13];

	if (!usb_bulk_recv(dev, dev->usb->endpoint_in, buf, sizeof(buf)))
		return false;
	if (memcmp(buf, "AWUS", 4))
		return transfer_error(dev, LIBUSB_ERROR_OTHER, "Invalid AWUS response");
	return true;
}

static bool aw_usb_read(feldev_handle *dev, void *data, size_t len)
{
	return aw_send_usb_request(dev, AW_USB_READ, len) &&
	       usb_bulk_recv(dev, dev->usb->endpoint_in, data, len) &&
	       aw_read_usb_response(dev);
}

static bool aw_send_fel_payload(feldev_handle *dev, int type,
				uint32_t addr, uint32_t length)
{
	struct aw_fel_request req = {
		.request = htole32(type),
		.address = htole32(addr),
		.length = htole32(length)
	};

	return aw_send_usb_request(dev, AW_USB_WRITE, sizeof(req)) &&
	       bulk_transfer(dev, dev->usb->endpoint_out, &req, sizeof(req), true);
}

static bool aw_send_fel_request(feldev_handle *dev, int type,
				uint32_t addr, uint32_t length)
{
	return aw_send_fel_payload(dev, type, addr, length) && aw_read_usb_response(dev);
}

static bool aw_read_fel_status(feldev_handle *dev)
{
	char buf[8];

	return aw_usb_read(dev, buf, sizeof(buf));
}

/* AW_FEL_VERSION request */
static bool aw_fel_get_version(feldev_handle *dev, struct aw_fel_version *buf)
{
	if (!aw_send_fel_request(dev, AW_FEL_VERSION, 0, 0) ||
	    !aw_usb_read(dev, buf, sizeof(*buf)) || !aw_read_fel_status(dev))
		return false;
	buf->soc_id = (le32toh(buf->soc_id) >> 8) & 0xFFFF;
	buf->unknown_0a = le32toh(buf->unknown_0a);
	buf->protocol = le16toh(buf->protocol);
	buf->scratchpad = le32toh(buf->scratchpad);
	buf->pad[0] = le32toh(buf->pad[0]);
	buf->pad[1] = le32toh(buf->pad[1]);
	return true;
}

/* AW_FEL_1_READ request */
bool aw_fel_read(feldev_handle *dev, uint32_t offset, void *buf, size_t len)
{
	return aw_send_fel_request(dev, AW_FEL_1_READ, offset, len) &&
	       aw_usb_read(dev, buf, len) && aw_read_fel_status(dev);
}

static bool aw_fel_write_raw(feldev_handle *dev, const void *buf, uint32_t offset,
			     size_t len, bool progress)
{
	return !len || (aw_send_fel_request(dev, AW_FEL_1_WRITE, offset, len) &&
			aw_send_usb_request(dev, AW_USB_WRITE, len) &&
			usb_bulk_send(dev, dev->usb->endpoint_out, buf, len, progress) &&
			aw_read_usb_response(dev) && aw_read_fel_status(dev));
}

/* AW_FEL_1_EXEC request */
bool aw_fel_execute(feldev_handle *dev, uint32_t offset)
{
	return aw_send_fel_request(dev, AW_FEL_1_EXEC, offset, 0) && aw_read_fel_status(dev);
}

void aw_fel_execute_may_disconnect(feldev_handle *dev, uint32_t offset)
{
	/* Both OUT transfers must succeed. Only the replies may be lost. */
	if (!aw_send_fel_payload(dev, AW_FEL_1_EXEC, offset, 0)) {
		fprintf(stderr, "Failed to send FEL EXEC request\n");
		exit(2);
	}
	dev->disconnected = true;
	dev->usb->deadline = monotonic_ms() + USB_DISCONNECT_TIMEOUT;
	/* The ROM may still need the status request after a short USB reply. */
	aw_read_usb_response(dev);
	aw_read_fel_status(dev);
}

static bool aw_disable_icache(feldev_handle *dev)
{
	soc_info_t *soc_info = dev->soc_info;
	uint32_t arm_code[] = {
		/* Clear SCTLR.I */
		htole32(0xee110f10), /* mrc 15, 0, r0, cr1, cr0, {0} ;SCTLR */
		htole32(0xe3c00a01), /* bic r0, r0, #0x1000 */
		htole32(0xee010f10), /* mcr 15, 0, r0, cr1, cr0, {0} ;SCTLR */
		/* Invalidate I-Cache */
		htole32(0xee070f15), /* mcr 15, 0, r0, cr7, cr5, {0} ;ICIALLU */
		/* Barrier to force instruction refetching */
		htole32(0xf57ff06f), /* isb sy */
		htole32(0xe12fff1e), /* bx  lr */
	};
	return aw_fel_write_raw(dev, arm_code, soc_info->scratch_addr, sizeof(arm_code), false) &&
	       aw_fel_execute(dev, soc_info->scratch_addr);
}

bool aw_fel_write(feldev_handle *dev, const void *buf, uint32_t offset, size_t len)
{
	if (dev->soc_info->flags & NEEDS_ICACHE_FIX &&
	    !dev->usb->icache_hacked) {
		if (!aw_disable_icache(dev))
			return false;
		dev->usb->icache_hacked = true;
	}
	return aw_fel_write_raw(dev, buf, offset, len, false);
}

/*
 * This function is a higher-level wrapper for the FEL write functionality.
 * Unlike aw_fel_write() above - which is reserved for internal use - this
 * routine optionally allows progress callbacks.
 */
void aw_fel_write_buffer(feldev_handle *dev, const void *buf, uint32_t offset,
			 size_t len, bool progress)
{
	aw_fel_write_raw(dev, buf, offset, len, progress);
}

/*
 * We don't want the scratch code/buffer to exceed a maximum size of 0x400 bytes
 * (256 32-bit words) on readl_n/writel_n transfers. To guarantee this, we have
 * to account for the amount of space the ARM code uses.
 */
#define LCODE_ARM_WORDS  12 /* word count of the [read/write]l_n scratch code */
#define LCODE_ARM_SIZE   (LCODE_ARM_WORDS << 2) /* code size in bytes */
#define LCODE_MAX_TOTAL  0x100 /* max. words in buffer */
#define LCODE_MAX_WORDS  (LCODE_MAX_TOTAL - LCODE_ARM_WORDS) /* data words */

/* multiple "readl" from sequential addresses to a destination buffer */
static bool aw_fel_readl_n(feldev_handle *dev, uint32_t addr,
			   uint32_t *dst, size_t count)
{
	if (count == 0) return true;
	if (count > LCODE_MAX_WORDS) {
		fprintf(stderr,
			"ERROR: Max. word count exceeded, truncating aw_fel_readl_n() transfer\n");
		count = LCODE_MAX_WORDS;
	}

	assert(LCODE_MAX_WORDS < 256); /* protect against corruption of ARM code */
	uint32_t arm_code[] = {
		htole32(0xe59f0020), /* ldr  r0, [pc, #32] ; ldr r0,[read_addr]  */
		htole32(0xe28f1024), /* add  r1, pc, #36   ; adr r1, read_data   */
		htole32(0xe59f201c), /* ldr  r2, [pc, #28] ; ldr r2,[read_count] */
		htole32(0xe3520000 + LCODE_MAX_WORDS), /* cmp	r2, #LCODE_MAX_WORDS */
		htole32(0xc3a02000 + LCODE_MAX_WORDS), /* movgt	r2, #LCODE_MAX_WORDS */
		/* read_loop: */
		htole32(0xe2522001), /* subs r2, r2, #1    ; r2 -= 1             */
		htole32(0x412fff1e), /* bxmi lr            ; return if (r2 < 0)  */
		htole32(0xe4903004), /* ldr  r3, [r0], #4  ; load and post-inc   */
		htole32(0xe4813004), /* str  r3, [r1], #4  ; store and post-inc  */
		htole32(0xeafffffa), /* b    read_loop                           */
		htole32(addr),       /* read_addr */
		htole32(count)       /* read_count */
		/* read_data (buffer) follows, i.e. values go here */
	};
	assert(sizeof(arm_code) == LCODE_ARM_SIZE);

	/* scratch buffer setup: transfers ARM code, including addr and count */
	uint32_t buffer[count];
	uint32_t scratch = dev->soc_info->scratch_addr;
	if (!aw_fel_write(dev, arm_code, scratch, sizeof(arm_code)) ||
	    !aw_fel_execute(dev, scratch) ||
	    !aw_fel_read(dev, scratch + LCODE_ARM_SIZE, buffer, sizeof(buffer)))
		return false;
	/* extract values to destination buffer */
	uint32_t *val = buffer;
	while (count-- > 0)
		*dst++ = le32toh(*val++);
	return true;
}

/*
 * aw_fel_readl_n() wrapper that can handle large transfers. If necessary,
 * those will be done in separate 'chunks' of no more than LCODE_MAX_WORDS.
 */
bool fel_readl_n(feldev_handle *dev, uint32_t addr, uint32_t *dst, size_t count)
{
	while (count > 0) {
		size_t n = count > LCODE_MAX_WORDS ? LCODE_MAX_WORDS : count;
		if (!aw_fel_readl_n(dev, addr, dst, n))
			return false;
		addr += n * sizeof(uint32_t);
		dst += n;
		count -= n;
	}
	return true;
}

/* multiple "writel" from a source buffer to sequential addresses */
static void aw_fel_writel_n(feldev_handle *dev, uint32_t addr,
			    uint32_t *src, size_t count)
{
	if (count == 0) return;
	if (count > LCODE_MAX_WORDS) {
		fprintf(stderr,
			"ERROR: Max. word count exceeded, truncating aw_fel_writel_n() transfer\n");
		count = LCODE_MAX_WORDS;
	}

	assert(LCODE_MAX_WORDS < 256); /* protect against corruption of ARM code */
	/*
	 * We need a fixed array size to allow for (partial) initialization,
	 * so we'll claim the maximum total number of words (0x100) here.
	 */
	uint32_t arm_code[LCODE_MAX_TOTAL] = {
		htole32(0xe59f0020), /* ldr  r0, [pc, #32] ; ldr r0,[write_addr] */
		htole32(0xe28f1024), /* add  r1, pc, #36   ; adr r1, write_data  */
		htole32(0xe59f201c), /* ldr  r2, [pc, #28] ; ldr r2,[write_count]*/
		htole32(0xe3520000 + LCODE_MAX_WORDS), /* cmp	r2, #LCODE_MAX_WORDS */
		htole32(0xc3a02000 + LCODE_MAX_WORDS), /* movgt	r2, #LCODE_MAX_WORDS */
		/* write_loop: */
		htole32(0xe2522001), /* subs r2, r2, #1    ; r2 -= 1             */
		htole32(0x412fff1e), /* bxmi lr            ; return if (r2 < 0)  */
		htole32(0xe4913004), /* ldr  r3, [r1], #4  ; load and post-inc   */
		htole32(0xe4803004), /* str  r3, [r0], #4  ; store and post-inc  */
		htole32(0xeafffffa), /* b    write_loop                          */
		htole32(addr),       /* write_addr */
		htole32(count)       /* write_count */
		/* write_data (buffer) follows, i.e. values taken from here */
	};

	/* copy values from source buffer */
	size_t i;
	for (i = 0; i < count; i++)
		arm_code[LCODE_ARM_WORDS + i] = htole32(*src++);
	/* scratch buffer setup: transfers ARM code and data */
	aw_fel_write(dev, arm_code, dev->soc_info->scratch_addr,
	             (LCODE_ARM_WORDS + count) * sizeof(uint32_t));
	/* execute, and we're done */
	aw_fel_execute(dev, dev->soc_info->scratch_addr);
}

/*
 * aw_fel_writel_n() wrapper that can handle large transfers. If necessary,
 * those will be done in separate 'chunks' of no more than LCODE_MAX_WORDS.
 */
void fel_writel_n(feldev_handle *dev, uint32_t addr, uint32_t *src, size_t count)
{
	while (count > 0) {
		size_t n = count > LCODE_MAX_WORDS ? LCODE_MAX_WORDS : count;
		aw_fel_writel_n(dev, addr, src, n);
		addr += n * sizeof(uint32_t);
		src += n;
		count -= n;
	}
}

/*
 * move (arbitrary byte count) data between addresses within SoC memory
 *
 * These functions try to copy as many bytes as possible using 32-bit word
 * transfers, and handle any unaligned bytes ('head' and 'tail') separately.
 *
 * This is useful for the same reasons that "readl"/"writel" were introduced:
 * Byte-oriented transfers ("string" copy) might not give the expected results
 * when accessing hardware registers, like e.g. the (G)PIO config/state.
 *
 * We have two different low-level functions, where the copy operation moves
 * upwards or downwards respectively. This allows a non-destructive "memmove"
 * wrapper to select the suitable one in case of memory overlap.
 */

static void fel_memcpy_up(feldev_handle *dev,
			  uint32_t dst_addr, uint32_t src_addr, size_t size)
{
	if (size == 0) return;
	/*
	 * copy "upwards", increasing destination and source addresses
	 */
	uint32_t arm_code[] = {
		htole32(0xe59f0054), /* ldr   r0, [pc, #84] ; ldr r0, [dst_addr] */
		htole32(0xe59f1054), /* ldr   r1, [pc, #84] ; ldr r1, [src_addr] */
		htole32(0xe59f2054), /* ldr   r2, [pc, #84] ; ldr r2, [size]     */
		htole32(0xe0413000), /* sub   r3, r1, r0    ; r3 = r1 - r0       */
		htole32(0xe3130003), /* tst   r3, #3        ; test lower bits    */
		htole32(0x1a00000b), /* bne   copyup_tail   ; unaligned copying  */
		/* copyup_head: */
		htole32(0xe3110003), /* tst   r1, #3        ; word-aligned?      */
		htole32(0x0a000004), /* beq   copyup_loop                        */
		htole32(0xe4d13001), /* ldrb  r3, [r1], #1  ; load and post-inc  */
		htole32(0xe4c03001), /* strb  r3, [r0], #1  ; store and post-inc */
		htole32(0xe2522001), /* subs  r2, r2, #1    ; r2 -= 1            */
		htole32(0x5afffff9), /* bpl   copyup_head   ; while (r2 >= 0)    */
		htole32(0xe12fff1e), /* bx    lr            ; early return       */
		/* copyup_loop: */
		htole32(0xe2522004), /* subs  r2, r2, #4    ; r2 -= 4            */
		htole32(0x54913004), /* ldrpl r3, [r1], #4  ; load and post-inc  */
		htole32(0x54803004), /* strpl r3, [r0], #4  ; store and post-inc */
		htole32(0x5afffffb), /* bpl   copyup_loop   ; while (r2 >= 0)    */
		htole32(0xe2822004), /* add   r2, r2, #4    ; remaining bytes    */
		/* copyup_tail: */
		htole32(0xe2522001), /* subs  r2, r2, #1    ; r2 -= 1            */
		htole32(0x412fff1e), /* bxmi  lr            ; return if (r2 < 0) */
		htole32(0xe4d13001), /* ldrb  r3, [r1], #1  ; load and post-inc  */
		htole32(0xe4c03001), /* strb  r3, [r0], #1  ; store and post-inc */
		htole32(0xeafffffa), /* b     copyup_tail                        */

		htole32(dst_addr), /* destination address */
		htole32(src_addr), /* source address */
		htole32(size),     /* size (= byte count) */
	};
	aw_fel_write(dev, arm_code, dev->soc_info->scratch_addr, sizeof(arm_code));
	aw_fel_execute(dev, dev->soc_info->scratch_addr);
}

static void fel_memcpy_down(feldev_handle *dev,
			    uint32_t dst_addr, uint32_t src_addr, size_t size)
{
	if (size == 0) return;
	/*
	 * This ARM code makes use of decreasing values in r2
	 * for memory indexing relative to the base addresses in r0 and r1.
	 */
	uint32_t arm_code[] = {
		htole32(0xe59f0058), /* ldr   r0, [pc, #88] ; ldr r0, [dst_addr] */
		htole32(0xe59f1058), /* ldr   r1, [pc, #88] ; ldr r1, [src_addr] */
		htole32(0xe59f2058), /* ldr   r2, [pc, #88] ; ldr r2, [size]     */
		htole32(0xe0403001), /* sub   r3, r0, r1    ; r3 = r0 - r1       */
		htole32(0xe3130003), /* tst   r3, #3        ; test lower bits    */
		htole32(0x1a00000c), /* bne   copydn_tail   ; unaligned copying  */
		/* copydn_head: */
		htole32(0xe0813002), /* add   r3, r1, r2    ; r3 = r1 + r2       */
		htole32(0xe3130003), /* tst   r3, #3        ; word-aligned?      */
		htole32(0x0a000004), /* beq   copydn_loop                        */
		htole32(0xe2522001), /* subs  r2, r2, #1    ; r2 -= 1            */
		htole32(0x412fff1e), /* bxmi  lr            ; early return       */
		htole32(0xe7d13002), /* ldrb  r3, [r1, r2]  ; load byte          */
		htole32(0xe7c03002), /* strb  r3, [r0, r2]  ; store byte         */
		htole32(0xeafffff7), /* b     copydn_head                        */
		/* copydn_loop: */
		htole32(0xe2522004), /* subs  r2, r2, #4    ; r2 -= 4            */
		htole32(0x57913002), /* ldrpl r3, [r1, r2]  ; load word          */
		htole32(0x57803002), /* strpl r3, [r0, r2]  ; store word         */
		htole32(0x5afffffb), /* bpl   copydn_loop   ; while (r2 >= 0)    */
		htole32(0xe2822004), /* add   r2, r2, #4    ; remaining bytes    */
		/* copydn_tail: */
		htole32(0xe2522001), /* subs  r2, r2, #1    ; r2 -= 1            */
		htole32(0x412fff1e), /* bxmi  lr            ; return if (r2 < 0) */
		htole32(0xe7d13002), /* ldrb  r3, [r1, r2]  ; load byte          */
		htole32(0xe7c03002), /* strb  r3, [r0, r2]  ; store byte         */
		htole32(0xeafffffa), /* b     copydn_tail                        */

		htole32(dst_addr), /* destination address */
		htole32(src_addr), /* source address */
		htole32(size),     /* size (= byte count) */
	};
	aw_fel_write(dev, arm_code, dev->soc_info->scratch_addr, sizeof(arm_code));
	aw_fel_execute(dev, dev->soc_info->scratch_addr);
}

void fel_memmove(feldev_handle *dev,
		 uint32_t dst_addr, uint32_t src_addr, size_t size)
{
	/*
	 * To ensure non-destructive operation, we need to select "downwards"
	 * copying if the destination overlaps the source region.
	 */
	if (dst_addr >= src_addr && dst_addr < (src_addr + size))
		fel_memcpy_down(dev, dst_addr, src_addr, size);
	else
		fel_memcpy_up(dev, dst_addr, src_addr, size);
}

/*
 * Bitwise manipulation of a 32-bit word at given address, via bit masks that
 * specify which bits to clear and which to set.
 */
void fel_clrsetbits_le32(feldev_handle *dev,
			 uint32_t addr, uint32_t clrbits, uint32_t setbits)
{
	uint32_t arm_code[] = {
		htole32(0xe59f0018), /*    0:  ldr   r0, [addr]              */
		htole32(0xe5901000), /*    4:  ldr   r1, [r0]                */
		htole32(0xe59f2014), /*    8:  ldr   r2, [clrbits]           */
		htole32(0xe1c11002), /*    c:  bic   r1, r1, r2              */
		htole32(0xe59f2010), /*   10:  ldr   r2, [setbits]           */
		htole32(0xe1811002), /*   14:  orr   r1, r1, r2              */
		htole32(0xe5801000), /*   18:  str   r1, [r0]                */
		htole32(0xe12fff1e), /*   1c:  bx    lr                      */

		htole32(addr),    /* address */
		htole32(clrbits), /* bits to clear */
		htole32(setbits), /* bits to set */
	};
	aw_fel_write(dev, arm_code, dev->soc_info->scratch_addr, sizeof(arm_code));
	aw_fel_execute(dev, dev->soc_info->scratch_addr);
}

/*
 * Memory access to the SID (root) keys proved to be unreliable for certain
 * SoCs. This function uses an alternative, register-based approach to retrieve
 * the values.
 */
static bool fel_get_sid_registers(feldev_handle *dev, uint32_t *result,
				   uint32_t offset, uint32_t length)
{
	uint32_t arm_code[] = {
		/* <sid_read_root_key>: */
		htole32(0xe59f0044), /*    0:  ldr   r0, [pc, #68]           */
		htole32(0xe59f1044), /*    4:  ldr   r1, [pc, #68]           */
		htole32(0xe28f3048), /*    8:  add   r3, pc, #72             */
		/* <sid_read_loop>: */
		htole32(0xe1a02801), /*    c:  lsl   r2, r1, #16             */
		htole32(0xe3822b2b), /*   10:  orr   r2, r2, #44032          */
		htole32(0xe3822002), /*   14:  orr   r2, r2, #2              */
		htole32(0xe5802040), /*   18:  str   r2, [r0, #64]           */
		/* <sid_read_wait>: */
		htole32(0xe5902040), /*   1c:  ldr   r2, [r0, #64]           */
		htole32(0xe3120002), /*   20:  tst   r2, #2                  */
		htole32(0x1afffffc), /*   24:  bne   1c <sid_read_wait>      */
		htole32(0xe5902060), /*   28:  ldr   r2, [r0, #96]           */
		htole32(0xe4832004), /*   2c:  str   r2, [r3], #4            */
		htole32(0xe2811004), /*   30:  add   r1, r1, #4              */
		htole32(0xe59f2018), /*   34:  ldr   r2, [pc, #24]           */
		htole32(0xe1510002), /*   38:  cmp   r1, r2                  */
		htole32(0x3afffff2), /*   3c:  bcc   c <sid_read_loop>       */
		htole32(0xe3a02000), /*   40:  mov   r2, #0                  */
		htole32(0xe5802040), /*   44:  str   r2, [r0, #64]           */
		htole32(0xe12fff1e), /*   48:  bx    lr                      */
		/* <sid_base>: */
		htole32(dev->soc_info->sid_base), /* SID base addr */
		/* <offset>: */
		htole32(offset),		/* first word to read */
		/* <end>: */
		htole32(offset + length),	/* where to stop to read */
		/* retrieved SID values go here */
	};
	uint32_t scratch = dev->soc_info->scratch_addr;
	if (!aw_fel_write(dev, arm_code, scratch, sizeof(arm_code)) ||
	    !aw_fel_execute(dev, scratch) ||
	    !aw_fel_read(dev, scratch + sizeof(arm_code), result, length))
		return false;
	for (unsigned i = 0; i < length / 4; i++)
		result[i] = le32toh(result[i]);
	return true;
}

/**
 * fel_read_sid() - Read the content of the SID eFuses.
 * @dev: device handle for the FEL device
 * @result: pointer of a buffer receiving the content of the eFuses
 * @offset: beginning of the eFuses area to read, in bytes
 * @length: length of the eFuses area to read, in bytes
 * @force_workaround: whether to use the MMIO register based read method
 *
 * Read the contents of the non-volatile eFuses stored in the SoC. The size
 * and supposed usage layout differs between SoCs, but the "root" key
 * (containing some unique serial number) is always in the first 128 bits.
 *
 * Return: 0 if the operation was successful, a negative error code otherwise.
 */
int fel_read_sid(feldev_handle *dev, uint32_t *result,
		 unsigned int offset, unsigned int length,
		 bool force_workaround)
{
	const soc_info_t *soc = dev->soc_info;

	if (!soc->sid_base)			/* SID unavailable */
		return -2;
	if ((offset & 3) || (length & 3))	/* needs to be 32-bit aligned */
		return -3;

	/*
	 * R528/T113 and the RISC-V D1 share a FEL ID. Both SID access
	 * methods below execute ARM code, so identify the R528 BootROM by
	 * its reset instruction first. This read uses only the FEL protocol.
	 */
	if (soc->soc_id == 0x1859) {
		uint32_t reset;

		if (!aw_fel_read(dev, 0, &reset, sizeof(reset)) ||
		    le32toh(reset) != 0xea000019)
			return -1;
	}

	if (soc->flags & NEEDS_SID_FIX || force_workaround)
		return fel_get_sid_registers(dev, result, offset, length) ? 0 : -1;
	return fel_readl_n(dev, soc->sid_base + soc->sid_offset + offset,
			   result, length / 4) ? 0 : -1;
}

void fel_format_sid(char *str, const uint32_t sid[4])
{
	snprintf(str, FEL_SID_STR_SIZE, "%08x:%08x:%08x:%08x",
		 sid[0], sid[1], sid[2], sid[3]);
}

bool feldev_read_sid_string(feldev_handle *dev, char *str)
{
	uint32_t sid[4];

	if (fel_read_sid(dev, sid, 0, sizeof(sid), false) < 0 ||
	    !(sid[0] | sid[1] | sid[2] | sid[3]))
		return false;
	fel_format_sid(str, sid);
	return true;
}

/* general functions, "FEL device" management */

static int feldev_get_endpoint(feldev_handle *dev)
{
	struct libusb_device *usb = libusb_get_device(dev->usb->handle);
	struct libusb_config_descriptor *config;
	int if_idx, set_idx, ep_idx, ret;
	const struct libusb_interface *iface;
	const struct libusb_interface_descriptor *setting;
	const struct libusb_endpoint_descriptor *ep;

	ret = libusb_get_active_config_descriptor(usb, &config);
	if (ret)
		return ret;

	for (if_idx = 0; if_idx < config->bNumInterfaces; if_idx++) {
		iface = config->interface + if_idx;

		for (set_idx = 0; set_idx < iface->num_altsetting; set_idx++) {
			setting = iface->altsetting + set_idx;

			for (ep_idx = 0; ep_idx < setting->bNumEndpoints; ep_idx++) {
				ep = setting->endpoint + ep_idx;

				/* Test for bulk transfer endpoint */
				if ((ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK)
				    != LIBUSB_TRANSFER_TYPE_BULK)
					continue;

				if ((ep->bEndpointAddress & LIBUSB_ENDPOINT_DIR_MASK)
				    == LIBUSB_ENDPOINT_IN)
					dev->usb->endpoint_in = ep->bEndpointAddress;
				else
					dev->usb->endpoint_out = ep->bEndpointAddress;
			}
		}
	}

	libusb_free_config_descriptor(config);
	if (!dev->usb->endpoint_in || !dev->usb->endpoint_out)
		return LIBUSB_ERROR_NOT_FOUND;
	return LIBUSB_SUCCESS;
}

/* claim USB interface associated with the libusb handle for a FEL device */
static int feldev_claim(feldev_handle *dev)
{
	int rc = libusb_claim_interface(dev->usb->handle, 0);
#if defined(__linux__)
	if (rc != LIBUSB_SUCCESS && libusb_kernel_driver_active(dev->usb->handle, 0) == 1 &&
	    libusb_detach_kernel_driver(dev->usb->handle, 0) == 0) {
		dev->usb->iface_detached = true;
		rc = libusb_claim_interface(dev->usb->handle, 0);
		if (rc)
			libusb_attach_kernel_driver(dev->usb->handle, 0);
	}
#endif
	return rc;
}

/* release USB interface associated with the libusb handle for a FEL device */
static void feldev_release(feldev_handle *dev)
{
	libusb_release_interface(dev->usb->handle, 0);
#if defined(__linux__)
	if (dev->usb->iface_detached)
		libusb_attach_kernel_driver(dev->usb->handle, 0);
#endif
}

static bool usb_device_matches(libusb_device *usb, uint16_t vid, uint16_t pid)
{
	struct libusb_device_descriptor desc;

	return !libusb_get_device_descriptor(usb, &desc) &&
	       desc.idVendor == vid && desc.idProduct == pid;
}

/* Takes ownership of handle. */
static feldev_handle *feldev_from_usb(libusb_device_handle *handle, bool probing,
				      uint64_t deadline)
{
	feldev_handle *dev = calloc(1, sizeof(*dev));
	if (!dev || !(dev->usb = calloc(1, sizeof(*dev->usb)))) {
		perror("Allocating FEL device");
		exit(1);
	}
	dev->usb->handle = handle;
	dev->usb->probing = probing;
	dev->usb->deadline = deadline;
	dev->usb_full_speed = libusb_get_device_speed(libusb_get_device(handle)) == LIBUSB_SPEED_FULL;

	int rc = feldev_claim(dev);
	if (rc)
		goto fail;
	rc = feldev_get_endpoint(dev);
	if (rc || !aw_fel_get_version(dev, &dev->soc_version)) {
		feldev_release(dev);
		goto fail;
	}
	get_soc_name_from_id(dev->soc_name, dev->soc_version.soc_id);
	dev->soc_info = get_soc_info_from_version(&dev->soc_version);
	return dev;

fail:
	if (!probing)
		usb_error(rc, "Opening FEL interface", 1);
	libusb_close(handle);
	free(dev->usb);
	free(dev);
	return NULL;
}

feldev_handle *feldev_open(int busnum, int devnum, uint16_t vendor_id, uint16_t product_id)
{
	libusb_device_handle *handle = NULL;

	if (!fel_lib_initialized)
		feldev_init();
	if (busnum < 0 || devnum < 0) {
		handle = libusb_open_device_with_vid_pid(NULL, vendor_id, product_id);
		if (!handle) {
			if (errno == EACCES)
				fprintf(stderr, "ERROR: You don't have permission to access Allwinner USB FEL device\n");
			else
				fprintf(stderr, "ERROR: Allwinner USB FEL device not found!\n");
			exit(1);
		}
	} else {
		libusb_device **list;
		ssize_t count = libusb_get_device_list(NULL, &list);
		if (count < 0)
			usb_error(count, "libusb_get_device_list()", 1);
		for (ssize_t i = 0; i < count; i++) {
			if (libusb_get_bus_number(list[i]) != busnum ||
			    libusb_get_device_address(list[i]) != devnum ||
			    !usb_device_matches(list[i], vendor_id, product_id))
				continue;
			int rc = libusb_open(list[i], &handle);
			if (rc)
				usb_error(rc, "libusb_open()", 1);
			break;
		}
		libusb_free_device_list(list, true);
		if (!handle) {
			fprintf(stderr, "ERROR: No FEL device at %03d:%03d\n", busnum, devnum);
			exit(1);
		}
	}
	return feldev_from_usb(handle, false, 0);
}

/* close FEL device (optional, dev may be NULL) */
void feldev_close(feldev_handle *dev)
{
	if (dev) {
		if (dev->usb->handle) {
			if (!dev->disconnected)
				feldev_release(dev);
			libusb_close(dev->usb->handle);
		}
		free(dev->usb); /* release memory allocated for felusb_handle */
	}
}

void feldev_init(void)
{
	int rc = libusb_init(NULL);
	if (rc != 0)
		usb_error(rc, "libusb_init()", 1);
	fel_lib_initialized = true;
}

void feldev_done(feldev_handle *dev)
{
	bool disconnected = dev && dev->disconnected;

	feldev_close(dev);
	free(dev);
	if (fel_lib_initialized && !disconnected) {
		libusb_exit(NULL);
		fel_lib_initialized = false;
	}
}

/* Ignore devices that were already at high speed before the switch. */
static bool was_present(libusb_device **before, libusb_device *device)
{
	for (; *before; before++)
		if (libusb_get_bus_number(*before) == libusb_get_bus_number(device) &&
		    libusb_get_device_address(*before) == libusb_get_device_address(device))
			return true;
	return false;
}

/* Either collect the device list or keep the handle whose SID was verified. */
static feldev_handle *scan_fel_devices(feldev_list_entry **entries, size_t *count,
				       const char *sid, libusb_device **before,
				       uint64_t deadline)
{
	libusb_device **usb;
	feldev_handle *match = NULL;
	size_t devices = 0;
	bool ambiguous = false;

	if (!fel_lib_initialized)
		feldev_init();
	ssize_t n = libusb_get_device_list(NULL, &usb);
	if (n < 0) {
		if (!before)
			usb_error(n, "libusb_get_device_list()", 1);
		return NULL;
	}
	if (entries) {
		*entries = calloc(n + 1, sizeof(**entries)); /* zero-terminated */
		if (!*entries) {
			perror("Allocating FEL device list");
			exit(1);
		}
	}

	for (ssize_t i = 0; i < n; i++) {
		libusb_device_handle *handle;

		if (before && monotonic_ms() >= deadline)
			break;
		if (!usb_device_matches(usb[i], AW_USB_VENDOR_ID, AW_USB_PRODUCT_ID))
			continue;
		if (before && (libusb_get_device_speed(usb[i]) != LIBUSB_SPEED_HIGH ||
			       was_present(before, usb[i])))
			continue;
		if (libusb_open(usb[i], &handle))
			continue;
		feldev_handle *dev = feldev_from_usb(handle, true, deadline);
		if (!dev)
			continue;

		if (entries) {
			feldev_list_entry *entry = *entries + devices++;
			entry->busnum = libusb_get_bus_number(usb[i]);
			entry->devnum = libusb_get_device_address(usb[i]);
			entry->soc_version = dev->soc_version;
			entry->soc_info = dev->soc_info;
			memcpy(entry->soc_name, dev->soc_name, sizeof(entry->soc_name));
			if (fel_read_sid(dev, entry->SID, 0, sizeof(entry->SID), false))
				memset(entry->SID, 0, sizeof(entry->SID));
		} else {
			char candidate[FEL_SID_STR_SIZE];

			if (feldev_read_sid_string(dev, candidate) && !strcmp(candidate, sid)) {
				if (!match) {
					match = dev;
					continue;
				}
				ambiguous = true;
			}
		}
		feldev_close(dev);
		free(dev);
		if (ambiguous)
			break;
	}
	libusb_free_device_list(usb, true);
	if (ambiguous) {
		feldev_close(match);
		free(match);
		fprintf(stderr, "Multiple FEL devices match SID %s\n", sid);
		exit(1);
	}
	if (count)
		*count = devices;
	if (match) {
		if (before && monotonic_ms() >= deadline) {
			feldev_close(match);
			free(match);
			return NULL;
		}
		match->usb->probing = false;
		match->usb->deadline = 0;
	}
	return match;
}

feldev_list_entry *list_fel_devices(size_t *count)
{
	feldev_list_entry *list;

	scan_fel_devices(&list, count, NULL, NULL, 0);
	return list;
}

feldev_handle *feldev_open_by_sid(const char *sid)
{
	return scan_fel_devices(NULL, NULL, sid, NULL, 0);
}

/* Consumes dev. Only a new high-speed enumeration can be the switched device. */
feldev_handle *feldev_exec_reconnect(feldev_handle *dev, uint32_t addr, const char *sid)
{
	libusb_device **before;
	ssize_t n = libusb_get_device_list(NULL, &before);
	if (n < 0)
		usb_error(n, "libusb_get_device_list()", 1);
	size_t kept = 0;
	for (ssize_t i = 0; i < n; i++) {
		if (libusb_get_device_speed(before[i]) == LIBUSB_SPEED_HIGH)
			before[kept++] = before[i];
		else
			libusb_unref_device(before[i]);
	}
	before[kept] = NULL;

	aw_fel_execute_may_disconnect(dev, addr);
	feldev_done(dev);

	uint64_t deadline = monotonic_ms() + FEL_REENUM_TIMEOUT_MS;
	do {
		dev = scan_fel_devices(NULL, NULL, sid, before, deadline);
		uint64_t now = monotonic_ms();
		if (dev || now >= deadline)
			break;
		unsigned ms = deadline - now < FEL_REENUM_RETRY_MS ?
			      deadline - now : FEL_REENUM_RETRY_MS;
		struct timespec req = { .tv_nsec = ms * 1000000 };
		nanosleep(&req, NULL);
	} while (monotonic_ms() < deadline);

	libusb_free_device_list(before, true);
	return dev;
}
