/* PE loader and module linker for the recompiled game.
 *
 * Responsibilities:
 *   - map each game module's sections into guest memory at its assigned base,
 *   - apply base relocations when the module is not at its preferred base
 *     (all four Starbreeze DLLs claim 0x10000000, so rebasing is mandatory),
 *   - resolve imports: Win32 calls become thunk addresses handled by
 *     srec_win32_call(), calls into other game modules become the guest address
 *     of the exported function, so modules call each other natively,
 *   - expose exports by decorated name and by ordinal.
 *
 * The host/Android layer supplies the raw PE file bytes; this file is portable C
 * and does no I/O of its own.
 */
#ifndef SREC_LOADER_H
#define SREC_LOADER_H

#include <stdint.h>
#include "srec.h"

typedef struct srec_export {
  const char *name;      /* decorated MSVC name, or NULL for ordinal-only */
  uint16_t ordinal;
  uint16_t pad;
  uint32_t rva;
} srec_export;

typedef struct srec_module_desc {
  const char *file;         /* e.g. "MSystem.dll" */
  uint32_t preferred_base;
  uint32_t assigned_base;
  uint32_t entry_rva;
  const srec_export *exports;
  unsigned export_count;
} srec_module_desc;

typedef struct srec_loaded_module {
  const srec_module_desc *desc;
  uint32_t base;
  uint32_t image_size;
  int mapped;
} srec_loaded_module;

extern const srec_module_desc g_modules[];
extern const unsigned g_module_count;

/* Map one module from its PE bytes.  Returns 0 on success. */
int srec_load_module(cpu_t *c, const srec_module_desc *desc,
                     const uint8_t *pe, uint32_t size, srec_loaded_module *out);

/* Map every module, then bind all imports (two-phase, so modules can import
 * from each other regardless of load order).  The platform layer provides the
 * file bytes through the callback. */
typedef int (*srec_read_file_fn)(const char *name, const uint8_t **data,
                                 uint32_t *size, void *user);
int srec_load_all(cpu_t *c, srec_read_file_fn read_fn, void *user);

/* Look up an export of any loaded module.  Returns 0 when unresolved. */
uint32_t srec_find_export(const char *dll, const char *name, uint32_t ordinal);

/* Guest address the program should start at (Enclave.exe entry). */
uint32_t srec_game_entry(void);

/* Emulate the Windows loader's static-import phase: call `attach` (the
 * DllMain(DLL_PROCESS_ATTACH) runner) for every game module the executable
 * imports, transitively, dependencies before their importers.  The executable
 * itself is not attached - its CRT initialiser *is* the guest entry point.
 * Returns the number of modules attached. */
typedef uint32_t (*srec_attach_fn)(cpu_t *c, uint32_t base);
int srec_attach_static_imports(cpu_t *c, srec_attach_fn attach);

/* Run-time module lookup used by the Win32 LoadLibraryA/GetProcAddress shims:
 * the game DLLs are already mapped, so a "load" just returns the base the
 * loader assigned. */
uint32_t srec_module_base(const char *name);
uint32_t srec_export_in_module(uint32_t base, const char *name);
const char *srec_module_name(uint32_t base);
void srec_module_dump(void);
uint32_t srec_find_import_slot(const char *name);

#endif