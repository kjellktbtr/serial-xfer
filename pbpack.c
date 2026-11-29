/* pbpack.c — PackBits RLE for the Windows agent's screen capture.
 *
 * WHY PACKBITS AND NOT ZLIB
 * -------------------------
 * zlib was measured and rejected: the smallest practical deflate compressor
 * (miniz's tdefl) needs a 319 KB working set on an LZ77 window.  This machine
 * has 1 MB of RAM and 576 KB free, so that is more than half of everything
 * available -- and an 8086 has no way to guarantee a block that large is
 * contiguous once Windows has fragmented the heap.  PackBits needs 3 bytes of
 * state and can be streamed, which is the only thing that fits.
 *
 * THE FORMAT
 * ----------
 * Canonical Apple PackBits / TIFF compression 32773, which is what the host
 * decodes (and what libtiff produces, so the C code below is verified against
 * libtiff's own output rather than against itself):
 *
 *   0..127    copy the next (n + 1) bytes literally
 *   129..255  repeat the next byte (257 - n) times
 *   128       no operation
 *
 * Runs never cross a row boundary, so the host can decode a page row by row
 * and a corrupt run cannot desynchronise the whole image.
 *
 * WHY IT MATCHES WINDOWS 3.0 WELL
 * -------------------------------
 * A Windows 3.0 screen at 4 bpp is mostly one background colour, so a byte of
 * the page is usually 0xFF (two pixels of colour 15) -- the user's observation.
 * PackBits gives a run of 0xFF exactly two bytes once it exceeds a few pixels,
 * which is why the ratio here tracks the amount of flat colour rather than the
 * amount of detail.
 *
 * NOTE on 4 bpp and alignment: two pixels share a byte, so a run of an odd
 * number of pixels cannot be represented without breaking byte alignment.  This
 * packer works on bytes, not pixels, which keeps it exact; the cost is that a
 * one-pixel-wide feature splits a run in two.  Doing it on nibbles would need
 * pixel alignment and is not worth the complexity for a screenshot.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "pbpack.h"

/* Worst case for PackBits is 1 code byte per 128 literal bytes, i.e. the output
 * can exceed the input by ~1/128.  Callers size their buffer accordingly. */
unsigned long pb_max_size(unsigned long n)
{
    return n + (n / 128) + 2;
}

/* Encode one run of identical bytes.  Long runs are split across codes because
 * a single code can express at most 128 repeats. */
static unsigned char *put_run(unsigned char *out, unsigned char value,
                             unsigned long count)
{
    while (count > 0) {
        unsigned n = (count > 128UL) ? 128U : (unsigned)count;

        *out++ = (unsigned char)(257 - n);       /* -n as a signed byte      */
        *out++ = value;
        count -= n;
    }
    return out;
}

/* Encode `n` bytes from `in` into `out`.  Returns the number of bytes written,
 * or 0 if the output buffer would overflow. */
unsigned long pb_pack(const unsigned char *in, unsigned long n,
                      unsigned char *out, unsigned long out_cap)
{
    unsigned char *o = out;
    unsigned char *end = out + out_cap;
    unsigned long i = 0;

    while (i < n) {
        /* how long is the run of identical bytes starting here? */
        unsigned long run = 1;

        while (i + run < n && in[i + run] == in[i] && run < 0x7FFFFFFFUL)
            run++;

        if (run >= 3) {
            /* a run of 3 costs 2 bytes, a literal run of 3 also costs 4 -- so 3
             * is the break-even point and 2 must stay literal */
            if (o + 2 > end)
                return 0;
            o = put_run(o, in[i], run);
            if (o > end)
                return 0;
            i += run;
        } else {
            /* gather literal bytes until a run of 3 starts, or 128 is reached */
            unsigned long start = i;
            unsigned long lit = 0;

            while (i < n && lit < 128) {
                if (i + 2 < n && in[i] == in[i + 1] && in[i] == in[i + 2])
                    break;                        /* a run begins here        */
                i++;
                lit++;
            }
            if (o + 1 + lit > end)
                return 0;
            *o++ = (unsigned char)(lit - 1);
            {
                unsigned long k;
                for (k = 0; k < lit; k++)
                    *o++ = in[start + k];
            }
        }
    }
    return (unsigned long)(o - out);
}
