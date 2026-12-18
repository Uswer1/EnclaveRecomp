/* stb_vorbis_api.h -- declarations only for the vendored decoder.
 *
 * `stb_vorbis.c` is the unmodified public-domain file from
 * https://github.com/nothings/stb (see the licence block at the end of that
 * file).  Its documented "header only" idiom is used here so the rest of the
 * audio subsystem can call it without compiling the implementation twice:
 * third_party/stb_vorbis.c is its own translation unit.
 *
 * STB_VORBIS_NO_STDIO drops the FILE*-based entry points: the banks are read
 * through audio_platform.h's af_* layer and handed to stb as a memory blob, so
 * there is nothing for the decoder to open itself.
 */
#ifndef ENCLAVE_STB_VORBIS_API_H
#define ENCLAVE_STB_VORBIS_API_H

#ifndef STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_STDIO 1
#endif
#ifndef STB_VORBIS_NO_PUSHDATA_API
#define STB_VORBIS_NO_PUSHDATA_API 1
#endif

#define STB_VORBIS_HEADER_ONLY 1
#include "third_party/stb_vorbis.c"
#undef STB_VORBIS_HEADER_ONLY

#endif /* ENCLAVE_STB_VORBIS_API_H */
