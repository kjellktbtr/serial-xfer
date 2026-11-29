/* pbpack.h — PackBits RLE used by the Windows agent's screen capture.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef PBPACK_H
#define PBPACK_H

unsigned long pb_max_size(unsigned long n);
unsigned long pb_pack(const unsigned char *in, unsigned long n,
                      unsigned char *out, unsigned long out_cap);

#endif /* PBPACK_H */
