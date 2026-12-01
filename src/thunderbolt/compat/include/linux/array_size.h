/* SPDX-License-Identifier: GPL-2.0 */
/* 6.10 moved ARRAY_SIZE() here; 5.10 has it in <linux/kernel.h> */
#if __has_include_next(<linux/array_size.h>)
#include_next <linux/array_size.h>
#else
#include <linux/kernel.h>
#endif
