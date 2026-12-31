/*
 * sh_miniz.h - Thin assertion wrapper for vendored miniz headers
 *
 * Enforces that every translation unit including miniz is compiled with the
 * authoritative MINIZ_DEFS contract defined in mk/toolchain.mk so that
 * struct layouts (e.g. mz_zip_archive_file_stat) and function prototypes
 * (e.g. mz_zip_get_cfile) agree with the vendored miniz objects.
 */

#ifndef SH_MINIZ_H
#define SH_MINIZ_H

#if !defined(MINIZ_NO_STDIO) || !defined(MINIZ_NO_TIME) || !defined(MINIZ_NO_ZLIB_COMPATIBLE_NAMES)
#error "All TUs including miniz must define MINIZ_NO_STDIO, MINIZ_NO_TIME, and MINIZ_NO_ZLIB_COMPATIBLE_NAMES (pass $(MINIZ_DEFS) from mk/toolchain.mk)"
#endif

#include "miniz.h"

#endif /* SH_MINIZ_H */
