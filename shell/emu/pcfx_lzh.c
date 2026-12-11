/* LZH / LHA archive support (PC-FXGA programs such as the GMAKER samples
 * ship as .lzh: Maze2D.lzh holds Maze2D/MAZE2D.EX beside its sources).
 *
 * Methods: -lh0- / -lz4- (stored), -lh1- (4 KiB LZSS + adaptive Huffman,
 * decoder adapted from LZHUF.C by Yoshizaki/Okumura via vendor/lzh), and
 * -lh4- .. -lh7- (static Huffman blocks, 4..64 KiB window).  Header levels
 * 0, 1 and 2.  Every file is CRC-16 checked.
 *
 * Plain C, no allocation beyond malloc/free and no file I/O in the decoder,
 * so the WASM build (whose libc cannot write files) uses PCFX_LzhForEach and
 * the native frontends use PCFX_LzhExtractMedia. */

#include "pcfx_lzh.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define LZH_MAX_ENTRY_SIZE 0x7FFFFFFFu

static void set_err(char* err, size_t err_size, const char* msg)
{
    if(err && err_size)
        snprintf(err, err_size, "%s", msg);
}

static uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t crc16(uint16_t crc, const uint8_t* p, size_t n)
{
    while(n--)
    {
        crc ^= *p++;
        for(int k = 0; k < 8; k++)
            crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0xA001) : (uint16_t)(crc >> 1);
    }
    return crc;
}

/* ---- MSB-first bit reader; reads past the end yield zeros (flagged). ---- */

typedef struct
{
    const uint8_t* p;
    size_t len, pos;
    uint32_t buf;
    int cnt;
    int overrun;
} BitIn;

static void bi_init(BitIn* b, const uint8_t* p, size_t len)
{
    memset(b, 0, sizeof(*b));
    b->p = p;
    b->len = len;
}

static unsigned bi_get(BitIn* b, int n) /* n <= 16 */
{
    if(!n)
        return 0;
    while(b->cnt < n)
    {
        uint32_t byte = 0;
        if(b->pos < b->len)
            byte = b->p[b->pos++];
        else
            b->overrun++;
        b->buf = (b->buf << 8) | byte;
        b->cnt += 8;
    }
    b->cnt -= n;
    return (b->buf >> b->cnt) & ((1u << n) - 1);
}

/* ---- -lh4- .. -lh7- ---- */

#define LH_NC 510
#define LH_NT 19
#define LH_NPMAX 17

/* Canonical Huffman (shorter codes first, symbols ascending within a length:
 * the order LHA's make_table assigns).  A table of one symbol with no bits
 * (the "n == 0" form) is held as fixed. */
typedef struct
{
    int fixed; /* >= 0: always this symbol */
    uint16_t count[17];
    uint16_t sym[LH_NC];
} Huff;

static int huff_build(Huff* h, const uint8_t* lens, int n)
{
    int offs[17];
    h->fixed = -1;
    memset(h->count, 0, sizeof(h->count));
    for(int i = 0; i < n; i++)
    {
        if(lens[i] > 16)
            return 0;
        h->count[lens[i]]++;
    }
    h->count[0] = 0;
    int left = 1;
    for(int l = 1; l <= 16; l++)
    {
        left <<= 1;
        left -= h->count[l];
        if(left < 0)
            return 0; /* over-subscribed */
    }
    offs[1] = 0;
    for(int l = 1; l < 16; l++)
        offs[l + 1] = offs[l] + h->count[l];
    for(int i = 0; i < n; i++)
        if(lens[i])
            h->sym[offs[lens[i]]++] = (uint16_t)i;
    return 1;
}

static int huff_decode(Huff* h, BitIn* b)
{
    if(h->fixed >= 0)
        return h->fixed;
    int code = 0, first = 0, index = 0;
    for(int l = 1; l <= 16; l++)
    {
        code |= (int)bi_get(b, 1);
        int c = h->count[l];
        if(code - first < c)
            return h->sym[index + (code - first)];
        index += c;
        first = (first + c) << 1;
        code <<= 1;
    }
    return -1;
}

static int read_pt_len(BitIn* b, Huff* h, int nn, int nbit, int i_special)
{
    uint8_t len[LH_NT > LH_NPMAX ? LH_NT : LH_NPMAX];
    int n = (int)bi_get(b, nbit);
    if(n == 0)
    {
        int c = (int)bi_get(b, nbit);
        if(c >= nn)
            return 0;
        h->fixed = c;
        return 1;
    }
    if(n > nn)
        return 0;
    int i = 0;
    while(i < n)
    {
        int c = (int)bi_get(b, 3);
        if(c == 7)
            while(bi_get(b, 1))
                if(++c > 16)
                    return 0;
        len[i++] = (uint8_t)c;
        if(i == i_special)
        {
            int z = (int)bi_get(b, 2);
            while(z-- > 0 && i < nn)
                len[i++] = 0;
        }
    }
    while(i < nn)
        len[i++] = 0;
    return huff_build(h, len, nn);
}

static int read_c_len(BitIn* b, Huff* c_h, Huff* pt)
{
    uint8_t len[LH_NC];
    int n = (int)bi_get(b, 9);
    if(n == 0)
    {
        int c = (int)bi_get(b, 9);
        if(c >= LH_NC)
            return 0;
        c_h->fixed = c;
        return 1;
    }
    if(n > LH_NC)
        return 0;
    int i = 0;
    while(i < n)
    {
        int c = huff_decode(pt, b);
        if(c < 0)
            return 0;
        if(c <= 2)
        {
            if(c == 0)
                c = 1;
            else if(c == 1)
                c = (int)bi_get(b, 4) + 3;
            else
                c = (int)bi_get(b, 9) + 20;
            if(i + c > LH_NC)
                return 0;
            while(c-- > 0)
                len[i++] = 0;
        }
        else
            len[i++] = (uint8_t)(c - 2);
    }
    while(i < LH_NC)
        len[i++] = 0;
    return huff_build(c_h, len, LH_NC);
}

static int decode_lhx(const uint8_t* in, size_t in_len, uint8_t* out, size_t out_len, int dicbit)
{
    const int np = dicbit + 1;
    const int pbit = dicbit <= 13 ? 4 : 5;
    const size_t dicmask = ((size_t)1 << dicbit) - 1;
    Huff* pt = (Huff*)malloc(sizeof(Huff));
    Huff* ch = (Huff*)malloc(sizeof(Huff));
    Huff* ph = (Huff*)malloc(sizeof(Huff));
    int ok = pt && ch && ph;
    BitIn b;
    bi_init(&b, in, in_len);
    size_t o = 0;
    unsigned blocksize = 0;

    while(ok && o < out_len)
    {
        if(blocksize == 0)
        {
            blocksize = bi_get(&b, 16);
            if(!read_pt_len(&b, pt, LH_NT, 5, 3) || !read_c_len(&b, ch, pt) || !read_pt_len(&b, ph, np, pbit, -1))
            {
                ok = 0;
                break;
            }
            if(blocksize == 0)
                blocksize = 0x10000; /* never seen, but 0 must not loop */
        }
        blocksize--;
        int c = huff_decode(ch, &b);
        if(c < 0)
        {
            ok = 0;
            break;
        }
        if(c < 256)
        {
            out[o++] = (uint8_t)c;
            continue;
        }
        size_t mlen = (size_t)(c - 256 + 3);
        int j = huff_decode(ph, &b);
        if(j < 0)
        {
            ok = 0;
            break;
        }
        size_t dist = j ? (((size_t)1 << (j - 1)) + bi_get(&b, j - 1)) : 0;
        dist += 1;
        if(dist > dicmask + 1)
        {
            ok = 0;
            break;
        }
        /* Before the window fills, LHA reads its initial fill (spaces). */
        for(size_t k = 0; k < mlen && o < out_len; k++, o++)
            out[o] = o >= dist ? out[o - dist] : (uint8_t)' ';
        if(b.overrun > 4)
            ok = 0;
    }
    free(pt);
    free(ch);
    free(ph);
    return ok && o == out_len;
}

/* ---- -lh1-: LZHUF (adaptive Huffman, 4 KiB window, 60-byte matches) ---- */

#define H1_N 4096
#define H1_F 60
#define H1_THRESHOLD 2
#define H1_N_CHAR (256 - H1_THRESHOLD + H1_F)
#define H1_T (H1_N_CHAR * 2 - 1)
#define H1_R (H1_T - 1)
#define H1_MAX_FREQ 0x8000

static const uint8_t h1_d_code[256] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,
    0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03,
    0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05,
    0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07,
    0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09,
    0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B,
    0x0C, 0x0C, 0x0C, 0x0C, 0x0D, 0x0D, 0x0D, 0x0D, 0x0E, 0x0E, 0x0E, 0x0E, 0x0F, 0x0F, 0x0F, 0x0F,
    0x10, 0x10, 0x10, 0x10, 0x11, 0x11, 0x11, 0x11, 0x12, 0x12, 0x12, 0x12, 0x13, 0x13, 0x13, 0x13,
    0x14, 0x14, 0x14, 0x14, 0x15, 0x15, 0x15, 0x15, 0x16, 0x16, 0x16, 0x16, 0x17, 0x17, 0x17, 0x17,
    0x18, 0x18, 0x19, 0x19, 0x1A, 0x1A, 0x1B, 0x1B, 0x1C, 0x1C, 0x1D, 0x1D, 0x1E, 0x1E, 0x1F, 0x1F,
    0x20, 0x20, 0x21, 0x21, 0x22, 0x22, 0x23, 0x23, 0x24, 0x24, 0x25, 0x25, 0x26, 0x26, 0x27, 0x27,
    0x28, 0x28, 0x29, 0x29, 0x2A, 0x2A, 0x2B, 0x2B, 0x2C, 0x2C, 0x2D, 0x2D, 0x2E, 0x2E, 0x2F, 0x2F,
    0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F,
};

/* d_len of LZHUF.C: 3 for i < 0x20, 4 below 0x50, 5 below 0x90, 6 below
 * 0xC0, 7 below 0xF0, 8 above. */
static int h1_d_len(unsigned i)
{
    return i < 0x20 ? 3 : i < 0x50 ? 4 : i < 0x90 ? 5 : i < 0xC0 ? 6 : i < 0xF0 ? 7 : 8;
}

typedef struct
{
    uint16_t freq[H1_T + 1];
    uint16_t prnt[H1_T + H1_N_CHAR];
    uint16_t son[H1_T];
} H1;

static void h1_start(H1* s)
{
    int i, j;
    for(i = 0; i < H1_N_CHAR; i++)
    {
        s->freq[i] = 1;
        s->son[i] = (uint16_t)(i + H1_T);
        s->prnt[i + H1_T] = (uint16_t)i;
    }
    for(i = 0, j = H1_N_CHAR; j <= H1_R; i += 2, j++)
    {
        s->freq[j] = (uint16_t)(s->freq[i] + s->freq[i + 1]);
        s->son[j] = (uint16_t)i;
        s->prnt[i] = s->prnt[i + 1] = (uint16_t)j;
    }
    s->freq[H1_T] = 0xFFFF;
    s->prnt[H1_R] = 0;
}

static void h1_reconst(H1* s)
{
    int i, j, k;
    unsigned f, l;
    for(i = 0, j = 0; i < H1_T; i++)
        if(s->son[i] >= H1_T)
        {
            s->freq[j] = (uint16_t)((s->freq[i] + 1) / 2);
            s->son[j] = s->son[i];
            j++;
        }
    for(i = 0, j = H1_N_CHAR; j < H1_T; i += 2, j++)
    {
        f = s->freq[j] = (uint16_t)(s->freq[i] + s->freq[i + 1]);
        for(k = j - 1; f < s->freq[k]; k--)
            ;
        k++;
        l = (unsigned)(j - k) * 2;
        memmove(&s->freq[k + 1], &s->freq[k], l);
        s->freq[k] = (uint16_t)f;
        memmove(&s->son[k + 1], &s->son[k], l);
        s->son[k] = (uint16_t)i;
    }
    for(i = 0; i < H1_T; i++)
    {
        if((k = s->son[i]) >= H1_T)
            s->prnt[k] = (uint16_t)i;
        else
            s->prnt[k] = s->prnt[k + 1] = (uint16_t)i;
    }
}

static void h1_update(H1* s, unsigned c)
{
    unsigned i, j, k, l;
    if(s->freq[H1_R] == H1_MAX_FREQ)
        h1_reconst(s);
    c = s->prnt[c + H1_T];
    do
    {
        k = ++s->freq[c];
        if(k > s->freq[l = c + 1])
        {
            while(k > s->freq[++l])
                ;
            l--;
            s->freq[c] = s->freq[l];
            s->freq[l] = (uint16_t)k;
            i = s->son[c];
            s->prnt[i] = (uint16_t)l;
            if(i < H1_T)
                s->prnt[i + 1] = (uint16_t)l;
            j = s->son[l];
            s->son[l] = (uint16_t)i;
            s->prnt[j] = (uint16_t)c;
            if(j < H1_T)
                s->prnt[j + 1] = (uint16_t)c;
            s->son[c] = (uint16_t)j;
            c = l;
        }
    } while((c = s->prnt[c]) != 0);
}

static int decode_lh1(const uint8_t* in, size_t in_len, uint8_t* out, size_t out_len)
{
    H1* s = (H1*)malloc(sizeof(H1));
    uint8_t* text = (uint8_t*)malloc(H1_N);
    if(!s || !text)
    {
        free(s);
        free(text);
        return 0;
    }
    BitIn b;
    bi_init(&b, in, in_len);
    h1_start(s);
    memset(text, ' ', H1_N);
    unsigned r = H1_N - H1_F;
    size_t o = 0;
    int ok = 1;
    while(o < out_len)
    {
        unsigned c = s->son[H1_R];
        while(c < H1_T)
            c = s->son[c + bi_get(&b, 1)];
        c -= H1_T;
        h1_update(s, c);
        if(c < 256)
        {
            out[o++] = (uint8_t)c;
            text[r++] = (uint8_t)c;
            r &= H1_N - 1;
        }
        else
        {
            unsigned i = bi_get(&b, 8);
            unsigned hi = (unsigned)h1_d_code[i] << 6;
            for(int j = h1_d_len(i) - 2; j > 0; j--)
                i = (i << 1) + bi_get(&b, 1);
            unsigned pos = (r - (hi | (i & 0x3F)) - 1) & (H1_N - 1);
            unsigned n = c - 255 + H1_THRESHOLD;
            for(unsigned k = 0; k < n && o < out_len; k++)
            {
                uint8_t v = text[(pos + k) & (H1_N - 1)];
                out[o++] = v;
                text[r++] = v;
                r &= H1_N - 1;
            }
        }
        if(b.overrun > 4)
        {
            ok = 0;
            break;
        }
    }
    free(s);
    free(text);
    return ok;
}

/* ---- archive walk ---- */

static void append_name(char* dst, size_t dst_size, const uint8_t* src, size_t n)
{
    size_t o = strlen(dst);
    for(size_t i = 0; i < n && o + 1 < dst_size; i++)
    {
        uint8_t ch = src[i];
        if(ch == 0xFF || ch == '\\')
            ch = '/';
        if(ch == 0)
            break;
        dst[o++] = (char)ch;
    }
    dst[o] = 0;
}

int PCFX_LzhForEach(const uint8_t* buf, size_t len, PCFX_LzhEntryFn fn, void* user, char* err, size_t err_size)
{
    size_t pos = 0;
    int files = 0;
    if(err && err_size)
        err[0] = 0;

    while(pos < len)
    {
        const uint8_t* h = buf + pos;
        size_t avail = len - pos;
        if(h[0] == 0)
            break; /* end-of-archive marker */
        if(avail < 24 || h[2] != '-' || h[6] != '-')
        {
            if(files == 0)
            {
                set_err(err, err_size, "The file is not an LZH/LHA archive.");
                return -1;
            }
            break; /* trailing junk (e.g. a self-extractor's padding) */
        }
        const int level = h[20];
        uint32_t csize = rd32(h + 7);
        const uint32_t osize = rd32(h + 11);
        char method[6];
        memcpy(method, h + 2, 5);
        method[5] = 0;
        char dir[1024] = "", name[1024] = "";
        uint16_t crc = 0;
        int have_crc = 0;
        size_t data_off;

        if(level == 0 || level == 1)
        {
            size_t hsize = (size_t)h[0] + 2;
            size_t nlen = h[21];
            if(hsize > avail || 22 + nlen > hsize)
                goto damaged;
            append_name(name, sizeof(name), h + 22, nlen);
            if(22 + nlen + 2 <= hsize)
            {
                crc = rd16(h + 22 + nlen);
                have_crc = 1;
            }
            data_off = hsize;
            if(level == 1)
            {
                /* Extension headers follow the base header and are counted
                 * in csize: [2-byte size][type][payload]..., size 0 ends. */
                if(hsize < 2)
                    goto damaged;
                size_t ext_size = rd16(h + hsize - 2);
                size_t p = hsize;
                while(ext_size)
                {
                    if(ext_size < 3 || p + ext_size > avail || ext_size > csize)
                        goto damaged;
                    const uint8_t* e = h + p;
                    if(e[0] == 0x01)
                    {
                        name[0] = 0;
                        append_name(name, sizeof(name), e + 1, ext_size - 3);
                    }
                    else if(e[0] == 0x02)
                        append_name(dir, sizeof(dir), e + 1, ext_size - 3);
                    csize -= (uint32_t)ext_size;
                    p += ext_size;
                    ext_size = rd16(e + ext_size - 2);
                }
                data_off = p;
            }
        }
        else if(level == 2)
        {
            size_t hsize = rd16(h);
            if(hsize < 26 || hsize > avail)
                goto damaged;
            crc = rd16(h + 21);
            have_crc = 1;
            size_t p = 24;
            size_t ext_size = rd16(h + 24);
            p = 26;
            while(ext_size)
            {
                if(ext_size < 3 || p + ext_size > hsize)
                    goto damaged;
                const uint8_t* e = h + p;
                if(e[0] == 0x01)
                    append_name(name, sizeof(name), e + 1, ext_size - 3);
                else if(e[0] == 0x02)
                    append_name(dir, sizeof(dir), e + 1, ext_size - 3);
                p += ext_size;
                ext_size = rd16(e + ext_size - 2);
            }
            data_off = hsize;
        }
        else
        {
            set_err(err, err_size, "The LZH archive uses an unsupported header level (only 0, 1 and 2).");
            return -1;
        }

        if(data_off + (size_t)csize > avail)
            goto damaged;
        const uint8_t* cdata = h + data_off;
        pos += data_off + csize;

        char full[2048];
        snprintf(full, sizeof(full), "%s%s%s", dir, (dir[0] && dir[strlen(dir) - 1] != '/') ? "/" : "", name);
        if(!strcmp(method, "-lhd-") || !full[0] || full[strlen(full) - 1] == '/')
            continue; /* directory entry */

        if(osize > LZH_MAX_ENTRY_SIZE)
        {
            set_err(err, err_size, "A file in the LZH archive is too large.");
            return -1;
        }
        uint8_t* out = (uint8_t*)malloc(osize ? osize : 1);
        if(!out)
        {
            set_err(err, err_size, "Out of memory while extracting the LZH archive.");
            return -1;
        }
        int ok;
        if(!strcmp(method, "-lh0-") || !strcmp(method, "-lz4-"))
        {
            ok = csize >= osize;
            if(ok)
                memcpy(out, cdata, osize);
        }
        else if(!strcmp(method, "-lh1-"))
            ok = decode_lh1(cdata, csize, out, osize);
        else if(method[1] == 'l' && method[2] == 'h' && method[3] >= '4' && method[3] <= '7')
        {
            static const int dicbits[4] = {12, 13, 15, 16};
            ok = decode_lhx(cdata, csize, out, osize, dicbits[method[3] - '4']);
        }
        else
        {
            free(out);
            snprintf(err, err_size, "The LZH archive uses an unsupported method %s (%s).", method, full);
            return -1;
        }
        if(ok && have_crc && crc16(0, out, osize) != crc)
            ok = 0;
        if(!ok)
        {
            free(out);
            snprintf(err, err_size, "A file in the LZH archive could not be extracted (corrupt data or CRC mismatch): %s",
                     full);
            return -1;
        }
        int keep = fn(user, full, out, osize, err, err_size);
        free(out);
        if(!keep)
        {
            if(err && err_size && !err[0])
                set_err(err, err_size, "The LZH archive could not be extracted.");
            return -1;
        }
        files++;
    }
    if(files == 0)
    {
        set_err(err, err_size, "The LZH archive holds no files.");
        return -1;
    }
    return files;

damaged:
    set_err(err, err_size, "The LZH archive is damaged (bad header).");
    return -1;
}

int PCFX_LzhIsArchivePath(const char* path)
{
    if(!path)
        return 0;
    size_t n = strlen(path);
    if(n < 4 || path[n - 4] != '.')
        return 0;
    char e[4] = {(char)tolower((unsigned char)path[n - 3]), (char)tolower((unsigned char)path[n - 2]),
                 (char)tolower((unsigned char)path[n - 1]), 0};
    return !strcmp(e, "lzh") || !strcmp(e, "lha");
}

int PCFX_LzhSanitizeName(const char* name, char* out, size_t out_size, char sep)
{
    size_t o = 0;
    const char* p = name;
    if(isalpha((unsigned char)p[0]) && p[1] == ':')
        p += 2;
    while(*p && o + 1 < out_size)
    {
        while(*p == '/' || *p == '\\')
            p++;
        const char* s = p;
        while(*p && *p != '/' && *p != '\\')
            p++;
        size_t n = (size_t)(p - s);
        if(!n || (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.'))
            continue;
        if(o + n + 2 > out_size)
            return 0;
        if(o)
            out[o++] = sep;
        for(size_t i = 0; i < n; i++)
        {
            char ch = s[i];
            if((unsigned char)ch < 0x20 || ch == ':' || ch == '*' || ch == '?' || ch == '"' || ch == '<' ||
               ch == '>' || ch == '|')
                ch = '_';
            out[o++] = ch;
        }
    }
    out[o] = 0;
    return o != 0;
}

/* ---- extraction to disk (native frontends) ---- */

#if !defined(PCFX_WASM)

#ifdef _WIN32
#include <direct.h>
#define LZH_MKDIR(p) _mkdir(p)
#define LZH_SEP '\\'
#define LZH_STRICMP _stricmp
#else
#include <strings.h>
#include <sys/stat.h>
#define LZH_MKDIR(p) mkdir((p), 0755)
#define LZH_SEP '/'
#define LZH_STRICMP strcasecmp
#endif

typedef struct
{
    const char* dest;
    size_t root_len;
    char best[4096];
    int best_rank, best_depth;
    size_t best_size;
} ExtractCtx;

static int media_rank(const char* path)
{
    static const char* const exts[] = {".m3u", ".cue", ".ccd", ".chd", ".toc", ".ex",
                                       ".exe", ".iso", ".img", ".bin", ".pcfxboot"};
    const char* dot = strrchr(path, '.');
    const char* sep = strrchr(path, LZH_SEP);
    if(!dot || (sep && dot < sep))
        return 0;
    for(size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++)
        if(!LZH_STRICMP(dot, exts[i]))
            return (int)i + 1;
    return 0;
}

static int extract_cb(void* user, const char* name, const uint8_t* data, size_t size, char* err, size_t err_size)
{
    ExtractCtx* x = (ExtractCtx*)user;
    char rel[2048], full[4096];
    if(!PCFX_LzhSanitizeName(name, rel, sizeof(rel), LZH_SEP))
        return 1;
    snprintf(full, sizeof(full), "%s%c%s", x->dest, LZH_SEP, rel);
    for(size_t i = x->root_len + 1; full[i]; i++)
        if(full[i] == LZH_SEP)
        {
            full[i] = 0;
            LZH_MKDIR(full);
            full[i] = LZH_SEP;
        }
    FILE* f = fopen(full, "wb");
    if(!f || (size && fwrite(data, 1, size, f) != size))
    {
        if(f)
            fclose(f);
        snprintf(err, err_size, "Could not write %s.", full);
        return 0;
    }
    if(fclose(f) != 0)
    {
        snprintf(err, err_size, "Could not write %s.", full);
        return 0;
    }
    int depth = 0;
    for(const char* p = rel; *p; p++)
        depth += *p == LZH_SEP;
    const int rank = media_rank(rel);
    if(rank && (!x->best_rank || rank < x->best_rank ||
                (rank == x->best_rank && (depth < x->best_depth || (depth == x->best_depth && size > x->best_size)))))
    {
        x->best_rank = rank;
        x->best_depth = depth;
        x->best_size = size;
        snprintf(x->best, sizeof(x->best), "%s", full);
    }
    return 1;
}

int PCFX_LzhExtractMedia(const char* lzh_path, const char* dest_dir, char* out_media, size_t out_media_size,
                         char* err, size_t err_size)
{
    if(out_media && out_media_size)
        out_media[0] = 0;
    FILE* f = fopen(lzh_path, "rb");
    if(!f)
    {
        set_err(err, err_size, "The LZH archive could not be opened.");
        return 0;
    }
    long fsize = -1;
    if(fseek(f, 0, SEEK_END) == 0)
        fsize = ftell(f);
    if(fsize <= 0 || fsize > 0x7FFFFFFFL || fseek(f, 0, SEEK_SET) != 0)
    {
        fclose(f);
        set_err(err, err_size, "The LZH archive could not be read.");
        return 0;
    }
    uint8_t* buf = (uint8_t*)malloc((size_t)fsize);
    if(!buf || fread(buf, 1, (size_t)fsize, f) != (size_t)fsize)
    {
        free(buf);
        fclose(f);
        set_err(err, err_size, "The LZH archive could not be read.");
        return 0;
    }
    fclose(f);

    ExtractCtx* x = (ExtractCtx*)calloc(1, sizeof(ExtractCtx));
    if(!x)
    {
        free(buf);
        set_err(err, err_size, "Out of memory.");
        return 0;
    }
    x->dest = dest_dir;
    x->root_len = strlen(dest_dir);
    LZH_MKDIR(dest_dir);
    int n = PCFX_LzhForEach(buf, (size_t)fsize, extract_cb, x, err, err_size);
    free(buf);
    int ok = n > 0;
    if(ok && !x->best_rank)
    {
        set_err(err, err_size, "The LZH archive holds no PC-FX disc image or executable "
                               "(.cue, .ccd, .chd, .toc, .m3u, .iso, .img, .bin, .ex, .exe).");
        ok = 0;
    }
    if(ok && out_media && out_media_size)
        snprintf(out_media, out_media_size, "%s", x->best);
    free(x);
    return ok;
}

#endif /* !PCFX_WASM */
