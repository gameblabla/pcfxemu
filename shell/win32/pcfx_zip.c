/* Zip archive support for the Win32 frontend.
 *
 * PC-FXGA software is HuEXE programs plus loose data files the program opens
 * through PIOLIB (Bully Off ships as GAME/BULLYOFF.EX with GAME/DAT/...), and
 * it is passed around as zip archives.  The core reads those data files from
 * the host file system next to the executable, so an archive is unpacked to a
 * folder (layout kept) and the media file inside it is loaded from there.
 * Disc images (.cue + .bin and the like) in a zip work the same way.
 *
 * Stored (0) and deflated (8) entries are supported, through zlib.  Zip64,
 * encryption and multi-part archives are refused.  Entry names are sanitised:
 * absolute paths, drive letters and ".." components never leave the folder.
 *
 * Plain C with stdio so it can also be built and tested on other hosts. */

#include "pcfx_zip.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>
#include <zlib.h>

#ifdef _WIN32
#include <direct.h>
#define PCFX_MKDIR(p) _mkdir(p)
#define PCFX_SEP '\\'
#else
#include <sys/stat.h>
#define PCFX_MKDIR(p) mkdir((p), 0755)
#define PCFX_SEP '/'
#endif

#define ZIP_MAX_ENTRY_SIZE   0x7FFFFFFFu        /* 2 GiB per file */
#define ZIP_MAX_TOTAL_SIZE   0xFFFFFFFFull      /* 4 GiB per archive */

static void set_err(char* err, size_t err_size, const char* msg)
{
    if(err && err_size)
        snprintf(err, err_size, "%s", msg);
}

static uint16_t rd16(const unsigned char* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const unsigned char* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

/* Turn a zip entry name into a relative host path below the extraction
 * folder.  Returns 0 when nothing usable is left (or the name is a folder). */
static int sanitize_entry_name(const char* name, size_t name_len, char* out, size_t out_size, int* is_dir)
{
    size_t o = 0;
    size_t i = 0;
    *is_dir = (name_len && (name[name_len - 1] == '/' || name[name_len - 1] == '\\'));
    /* Skip a drive letter. */
    if(name_len >= 2 && name[1] == ':')
        i = 2;
    while(i < name_len)
    {
        while(i < name_len && (name[i] == '/' || name[i] == '\\'))
            i++;
        size_t start = i;
        while(i < name_len && name[i] != '/' && name[i] != '\\')
            i++;
        size_t len = i - start;
        if(!len)
            continue;
        if((len == 1 && name[start] == '.') || (len == 2 && name[start] == '.' && name[start + 1] == '.'))
            continue;
        if(o + len + 2 >= out_size)
            return 0;
        if(o)
            out[o++] = PCFX_SEP;
        for(size_t k = 0; k < len; k++)
        {
            unsigned char c = (unsigned char)name[start + k];
            if(c < 0x20 || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
                c = '_';
            out[o++] = (char)c;
        }
        /* Windows drops trailing dots and spaces from names. */
        while(o && (out[o - 1] == '.' || out[o - 1] == ' ') && out[o - 1] != PCFX_SEP)
            out[o - 1] = '_';
    }
    out[o] = 0;
    return o != 0;
}

/* Create every folder in path (a file path: the last component is left). */
static void make_parent_dirs(char* path, size_t root_len)
{
    for(size_t i = root_len + 1; path[i]; i++)
    {
        if(path[i] == PCFX_SEP)
        {
            path[i] = 0;
            PCFX_MKDIR(path);
            path[i] = PCFX_SEP;
        }
    }
}

static int extract_entry(FILE* zf, uint32_t local_off, uint16_t method, uint32_t csize, uint32_t usize,
                         uint32_t crc_expect, const char* out_path, char* err, size_t err_size)
{
    unsigned char lh[30];
    if(fseek(zf, (long)local_off, SEEK_SET) != 0 || fread(lh, 1, 30, zf) != 30 || rd32(lh) != 0x04034b50u)
    {
        set_err(err, err_size, "The zip archive is damaged (bad local header).");
        return 0;
    }
    const long data_off = (long)local_off + 30 + rd16(lh + 26) + rd16(lh + 28);
    if(fseek(zf, data_off, SEEK_SET) != 0)
    {
        set_err(err, err_size, "The zip archive is damaged (bad entry offset).");
        return 0;
    }

    FILE* of = fopen(out_path, "wb");
    if(!of)
    {
        set_err(err, err_size, "Could not create a file in the extraction folder.");
        return 0;
    }

    unsigned char in[65536];
    unsigned char outbuf[65536];
    uLong crc = crc32(0L, Z_NULL, 0);
    uint32_t written = 0;
    int ok = 1;

    if(method == 0)
    {
        uint32_t left = csize;
        if(csize != usize)
            ok = 0;
        while(ok && left)
        {
            size_t n = left > sizeof(in) ? sizeof(in) : left;
            if(fread(in, 1, n, zf) != n || fwrite(in, 1, n, of) != n)
                ok = 0;
            else
            {
                crc = crc32(crc, in, (uInt)n);
                written += (uint32_t)n;
                left -= (uint32_t)n;
            }
        }
    }
    else
    {
        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        if(inflateInit2(&zs, -MAX_WBITS) != Z_OK)
            ok = 0;
        uint32_t left = csize;
        int zr = Z_OK;
        while(ok && zr != Z_STREAM_END)
        {
            if(!zs.avail_in)
            {
                if(!left)
                {
                    ok = 0;
                    break;
                }
                size_t n = left > sizeof(in) ? sizeof(in) : left;
                if(fread(in, 1, n, zf) != n)
                {
                    ok = 0;
                    break;
                }
                left -= (uint32_t)n;
                zs.next_in = in;
                zs.avail_in = (uInt)n;
            }
            zs.next_out = outbuf;
            zs.avail_out = sizeof(outbuf);
            zr = inflate(&zs, Z_NO_FLUSH);
            if(zr != Z_OK && zr != Z_STREAM_END)
            {
                ok = 0;
                break;
            }
            size_t got = sizeof(outbuf) - zs.avail_out;
            if(got)
            {
                if((uint64_t)written + got > usize || fwrite(outbuf, 1, got, of) != got)
                {
                    ok = 0;
                    break;
                }
                crc = crc32(crc, outbuf, (uInt)got);
                written += (uint32_t)got;
            }
        }
        inflateEnd(&zs);
    }

    if(fclose(of) != 0)
        ok = 0;
    if(ok && (written != usize || (uint32_t)crc != crc_expect))
        ok = 0;
    if(!ok)
    {
        remove(out_path);
        set_err(err, err_size, "A file in the zip archive could not be extracted (corrupt data or CRC mismatch).");
    }
    return ok;
}

/* Lower rank wins.  0 = not something the emulator loads. */
static int media_rank(const char* path)
{
    static const char* const exts[] = {
        ".m3u", ".cue", ".ccd", ".chd", ".toc", ".ex", ".exe", ".iso", ".img", ".bin", ".pcfxboot"
    };
    const char* dot = strrchr(path, '.');
    const char* sep = strrchr(path, PCFX_SEP);
    if(!dot || (sep && dot < sep))
        return 0;
    for(size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++)
    {
#ifdef _WIN32
        if(!_stricmp(dot, exts[i]))
#else
        if(!strcasecmp(dot, exts[i]))
#endif
            return (int)i + 1;
    }
    return 0;
}

static int path_depth(const char* rel)
{
    int d = 0;
    for(; *rel; rel++)
        if(*rel == PCFX_SEP)
            d++;
    return d;
}

int PCFX_ZipIsArchivePath(const char* path)
{
    if(!path)
        return 0;
    size_t n = strlen(path);
    if(n < 4)
        return 0;
    const char* e = path + n - 4;
    return e[0] == '.' && tolower((unsigned char)e[1]) == 'z' && tolower((unsigned char)e[2]) == 'i' &&
           tolower((unsigned char)e[3]) == 'p';
}

int PCFX_ZipExtractMedia(const char* zip_path, const char* dest_dir, char* out_media, size_t out_media_size,
                         char* err, size_t err_size)
{
    if(out_media && out_media_size)
        out_media[0] = 0;

    FILE* zf = fopen(zip_path, "rb");
    if(!zf)
    {
        set_err(err, err_size, "The zip archive could not be opened.");
        return 0;
    }

    /* End of central directory: the last 22..(22+65535) bytes. */
    if(fseek(zf, 0, SEEK_END) != 0)
    {
        fclose(zf);
        set_err(err, err_size, "The zip archive could not be read.");
        return 0;
    }
    long fsize = ftell(zf);
    if(fsize < 22)
    {
        fclose(zf);
        set_err(err, err_size, "The file is not a zip archive.");
        return 0;
    }
    long tail = fsize < 22 + 65535 ? fsize : 22 + 65535;
    unsigned char* buf = (unsigned char*)malloc((size_t)tail);
    if(!buf || fseek(zf, fsize - tail, SEEK_SET) != 0 || fread(buf, 1, (size_t)tail, zf) != (size_t)tail)
    {
        free(buf);
        fclose(zf);
        set_err(err, err_size, "The zip archive could not be read.");
        return 0;
    }
    long eocd = -1;
    for(long i = tail - 22; i >= 0; i--)
        if(rd32(buf + i) == 0x06054b50u)
        {
            eocd = i;
            break;
        }
    if(eocd < 0)
    {
        free(buf);
        fclose(zf);
        set_err(err, err_size, "The file is not a zip archive (no central directory).");
        return 0;
    }
    const uint16_t disk = rd16(buf + eocd + 4);
    const uint16_t cd_disk = rd16(buf + eocd + 6);
    const uint16_t entries = rd16(buf + eocd + 10);
    const uint32_t cd_size = rd32(buf + eocd + 12);
    const uint32_t cd_off = rd32(buf + eocd + 16);
    free(buf);
    if(disk != 0 || cd_disk != 0)
    {
        fclose(zf);
        set_err(err, err_size, "Multi-part zip archives are not supported.");
        return 0;
    }
    if(entries == 0xFFFF || cd_off == 0xFFFFFFFFu || cd_size == 0xFFFFFFFFu)
    {
        fclose(zf);
        set_err(err, err_size, "Zip64 archives are not supported.");
        return 0;
    }
    if((uint64_t)cd_off + cd_size > (uint64_t)fsize)
    {
        fclose(zf);
        set_err(err, err_size, "The zip archive is damaged (bad central directory).");
        return 0;
    }

    unsigned char* cd = (unsigned char*)malloc(cd_size ? cd_size : 1);
    if(!cd || fseek(zf, (long)cd_off, SEEK_SET) != 0 || fread(cd, 1, cd_size, zf) != cd_size)
    {
        free(cd);
        fclose(zf);
        set_err(err, err_size, "The zip archive could not be read.");
        return 0;
    }

    PCFX_MKDIR(dest_dir);
    const size_t root_len = strlen(dest_dir);

    char best[4096];
    int best_rank = 0, best_depth = 0;
    uint32_t best_size = 0;
    best[0] = 0;
    uint64_t total = 0;
    int ok = 1;
    uint32_t pos = 0;

    for(uint32_t e = 0; e < entries && ok; e++)
    {
        if(pos + 46 > cd_size || rd32(cd + pos) != 0x02014b50u)
        {
            set_err(err, err_size, "The zip archive is damaged (bad directory entry).");
            ok = 0;
            break;
        }
        const unsigned char* h = cd + pos;
        const uint16_t flags = rd16(h + 8);
        const uint16_t method = rd16(h + 10);
        const uint32_t crc = rd32(h + 16);
        const uint32_t csize = rd32(h + 20);
        const uint32_t usize = rd32(h + 24);
        const uint16_t nlen = rd16(h + 28);
        const uint16_t xlen = rd16(h + 30);
        const uint16_t clen = rd16(h + 32);
        const uint32_t loff = rd32(h + 42);
        if(pos + 46u + nlen + xlen + clen > cd_size)
        {
            set_err(err, err_size, "The zip archive is damaged (bad directory entry).");
            ok = 0;
            break;
        }
        const char* name = (const char*)(h + 46);
        pos += 46u + nlen + xlen + clen;

        char rel[2048];
        int is_dir = 0;
        if(!sanitize_entry_name(name, nlen, rel, sizeof(rel), &is_dir))
            continue;
        char full[4096];
        snprintf(full, sizeof(full), "%s%c%s", dest_dir, PCFX_SEP, rel);
        if(is_dir)
        {
            make_parent_dirs(full, root_len);
            PCFX_MKDIR(full);
            continue;
        }
        if(flags & 1)
        {
            set_err(err, err_size, "Encrypted zip archives are not supported.");
            ok = 0;
            break;
        }
        if(method != 0 && method != 8)
        {
            set_err(err, err_size, "The zip archive uses a compression method other than store/deflate.");
            ok = 0;
            break;
        }
        if(csize == 0xFFFFFFFFu || usize == 0xFFFFFFFFu || loff == 0xFFFFFFFFu)
        {
            set_err(err, err_size, "Zip64 archives are not supported.");
            ok = 0;
            break;
        }
        total += usize;
        if(usize > ZIP_MAX_ENTRY_SIZE || total > ZIP_MAX_TOTAL_SIZE)
        {
            set_err(err, err_size, "The zip archive is too large to extract.");
            ok = 0;
            break;
        }
        make_parent_dirs(full, root_len);
        if(!extract_entry(zf, loff, method, csize, usize, crc, full, err, err_size))
        {
            ok = 0;
            break;
        }

        /* Prefer the best media kind, then the shallowest, then the largest:
         * a GMAKER archive can hold helper programs next to the game (Bully
         * Off's GAME/SOUND.EX, 30 KB, beside GAME/BULLYOFF.EX, 383 KB). */
        const int rank = media_rank(rel);
        const int depth = path_depth(rel);
        if(rank && (!best_rank || rank < best_rank ||
                    (rank == best_rank && (depth < best_depth || (depth == best_depth && usize > best_size)))))
        {
            best_rank = rank;
            best_depth = depth;
            best_size = usize;
            snprintf(best, sizeof(best), "%s", full);
        }
    }

    free(cd);
    fclose(zf);
    if(!ok)
        return 0;
    if(!best_rank)
    {
        set_err(err, err_size, "The zip archive holds no PC-FX disc image or executable "
                               "(.cue, .ccd, .chd, .toc, .m3u, .iso, .img, .bin, .ex, .exe).");
        return 0;
    }
    if(out_media && out_media_size)
        snprintf(out_media, out_media_size, "%s", best);
    return 1;
}
