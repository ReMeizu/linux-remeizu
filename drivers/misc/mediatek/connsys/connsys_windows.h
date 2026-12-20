/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MTK_CONNSYS_WINDOWS_H
#define _MTK_CONNSYS_WINDOWS_H

#include <linux/string.h>
#include <linux/types.h>

/* Register block indices for the exclusive "reg"/"reg-names" binding */
enum connsys_reg_block {
	CONNSYS_REG_MCU = 0,		/* CONN MCU configuration	  */
	CONNSYS_REG_BTIF,		/* STP transport UART		  */
	CONNSYS_REG_MAX,
};

/* The last two binding entries are optional APDMA channels, not mapped here. */
static const char * const connsys_window_names[] = {
	[CONNSYS_REG_MCU] = "mcu",
	[CONNSYS_REG_BTIF] = "btif",
	[CONNSYS_REG_MAX] = "btif_tx_dma",
	[CONNSYS_REG_MAX + 1] = "btif_rx_dma",
};

struct connsys_window {
	const char *name;
	__u64 start;
	__u64 end;
};

static inline int connsys_valid_window_count(int count)
{
	return count == CONNSYS_REG_MAX || count == CONNSYS_REG_MAX + 2;
}

/* Check translated, inclusive byte ranges before requesting any resource. */
static inline const char *
connsys_check_window(const struct connsys_window *windows, unsigned int i,
		     unsigned int last_offset)
{
	const struct connsys_window *w = &windows[i];
	unsigned int j;

	if (!w->name || strcmp(w->name, connsys_window_names[i]))
		return "missing or unexpected reg-name";
	if (w->start > w->end || w->end - w->start == ~(__u64)0 ||
	    (w->start & 3) || (w->end & 3) != 3)
		return "invalid or unaligned range";
	if ((__u64)last_offset + 3 > w->end - w->start)
		return "32-bit register outside range";
	for (j = 0; j < i; j++)
		if (w->start <= windows[j].end && windows[j].start <= w->end)
			return "overlaps an earlier register window";

	return NULL;
}

#endif /* _MTK_CONNSYS_WINDOWS_H */
