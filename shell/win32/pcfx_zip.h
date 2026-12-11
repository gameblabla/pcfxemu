#ifndef PCFX_ZIP_H
#define PCFX_ZIP_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Nonzero when path ends in ".zip" (any case). */
int PCFX_ZipIsArchivePath(const char* path);

/* Extract every file of zip_path below dest_dir (created if missing, layout
 * kept, existing files overwritten) and return in out_media the loadable file
 * found in it: a disc image (.m3u/.cue/.ccd/.chd/.toc first) or a HuEXE /
 * PC-FX executable; among files of one kind the shallowest, then the largest.
 * Returns 1 on success; on failure 0 with a message in err. */
int PCFX_ZipExtractMedia(const char* zip_path, const char* dest_dir, char* out_media, size_t out_media_size,
                         char* err, size_t err_size);

#ifdef __cplusplus
}
#endif

#endif
