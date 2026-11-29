/**
 * @file imports.c
 * @brief Dynamic import lookup router across all subsystem tables.
 */
#include <string.h>

#include "imports.h"
#include "objc_rt.h"

static const struct {
    const import_entry *table;
    const int *count;
} tables[] = {
    {patch_imports, &patch_imports_count},
    {gcd_imports, &gcd_imports_count},
    {libcxx_imports, &libcxx_imports_count}, // libc++ (std::__1) before cxx.c (shared Itanium names) // before the others: replaces their older GCD / blocks stubs
    {darwin_imports, &darwin_imports_count},
    {darwin_ext_imports, &darwin_ext_imports_count},
    {gles_imports, &gles_imports_count},
    {coreaudio_imports, &coreaudio_imports_count},
    {objc_imports, &objc_imports_count},
    {foundation_imports, &foundation_imports_count},
    {foundation_ext_imports, &foundation_ext_imports_count},
    {uikit_imports, &uikit_imports_count},
    {text_imports, &text_imports_count},
    {cg_imports, &cg_imports_count},
    {sqlite_imports, &sqlite_imports_count},
    {audio_imports, &audio_imports_count},
    {cxx_imports, &cxx_imports_count},
};

const import_entry *imports_lookup(const char *name) {
    for (unsigned t = 0; t < sizeof(tables) / sizeof(tables[0]); t++) {
        if (!tables[t].table || !tables[t].count)
            continue;
        for (int i = 0; i < *tables[t].count; i++) {
            if (!strcmp(tables[t].table[i].name, name))
                return &tables[t].table[i];
        }
    }
    return objc_import_lookup(name);
}
