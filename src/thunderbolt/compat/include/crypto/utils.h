/* SPDX-License-Identifier: GPL-2.0 */
/* 6.6 moved crypto_memneq() here from <crypto/algapi.h> */
#if __has_include_next(<crypto/utils.h>)
#include_next <crypto/utils.h>
#else
#include <crypto/algapi.h>
#endif
