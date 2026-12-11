#ifndef PCFX_LZH_H
#define PCFX_LZH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Nonzero when path ends in ".lzh" or ".lha" (any case). */
int PCFX_LzhIsArchivePath(const char* path);

/* Called once per file of the archive, in archive order.  name is the stored
 * path with '/' separators (not sanitised; see PCFX_LzhSanitizeName).  Return
 * 0 to stop the walk (PCFX_LzhForEach then fails with the message already in
 * err, or a generic one). */
typedef int (*PCFX_LzhEntryFn)(void* user, const char* name, const uint8_t* data, size_t size, char* err,
                               size_t err_size);

/* Decode every file of an LZH/LHA archive held in memory.  Methods -lh0-,
 * -lz4-, -lh1-, -lh4- .. -lh7-; header levels 0, 1 and 2.  CRC-16 checked.
 * Returns the number of files on success, -1 on failure (message in err). */
int PCFX_LzhForEach(const uint8_t* buf, size_t len, PCFX_LzhEntryFn fn, void* user, char* err, size_t err_size);

/* Turn an archive name into a relative path below the extraction folder,
 * using sep as separator: absolute paths, drive letters, "." and ".."
 * components are dropped.  Returns 0 when nothing usable is left. */
int PCFX_LzhSanitizeName(const char* name, char* out, size_t out_size, char sep);

/* Same contract as PCFX_ZipExtractMedia: unpack lzh_path below dest_dir
 * (layout kept) and return in out_media the disc image or PC-FX executable
 * found in it (.m3u/.cue/.ccd/.chd/.toc, then .ex/.exe ...; shallowest, then
 * largest).  Returns 1 on success, 0 with a message in err. */
int PCFX_LzhExtractMedia(const char* lzh_path, const char* dest_dir, char* out_media, size_t out_media_size,
                         char* err, size_t err_size);

#ifdef __cplusplus
}
#endif

#endif
