/* Weak fallbacks for the optional COM trampoline hook (port/audio provides the
 * real implementation when it is compiled in). */
#include "srec.h"

#if defined(__clang__) || defined(__GNUC__)
#define SREC_WEAK __attribute__((weak))
#else
#define SREC_WEAK
#endif

SREC_WEAK int win_audio_com_dispatch_probe(uint32_t pc) { (void)pc; return 0; }
SREC_WEAK int win_audio_com_dispatch(cpu_t *cpu, uint32_t pc) {
  (void)cpu; (void)pc; return 0;
}
