/* SPDX-License-Identifier: GPL-2.0 */
/* 5.11 renamed <crypto/sha.h> */
#if __has_include_next(<crypto/sha2.h>)
#include_next <crypto/sha2.h>
#else
#include <crypto/sha.h>
#endif
