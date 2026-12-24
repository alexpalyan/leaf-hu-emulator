/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "plugins/qemu-plugin.h"
#include "qemu/error-report.h"
#include "clarion_qy8_render_catalog.h"

#define O32_COMPRESSED 0x2000u
/* Windows CE kernel ROMHDR slots occupy this virtual address range. */
#define CE_KERNEL_START 0x80000000u
#define CE_KERNEL_END   0x90000000u
#define CE_KERNEL_STEP  0x00010000u

static uint32_t active_signature;
static uint32_t active_romhdr;
static uint64_t catalog_generation;
static gboolean catalog_complete;
static gboolean no_romhdr_reported;
static GPtrArray *export_history;

static gboolean read_guest(uint64_t address, size_t size, GByteArray *bytes)
{
    return qemu_plugin_read_memory_vaddr(address, bytes, size) &&
           bytes->len == size;
}

static gboolean read_guest_u16(uint64_t address, uint16_t *value)
{
    GByteArray *bytes = g_byte_array_new();
    gboolean ok = read_guest(address, 2, bytes);

    if (ok) {
        memcpy(value, bytes->data, sizeof(*value));
    }
    g_byte_array_unref(bytes);
    return ok;
}

static gboolean read_guest_u32(uint64_t address, uint32_t *value)
{
    GByteArray *bytes = g_byte_array_new();
    gboolean ok = read_guest(address, 4, bytes);

    if (ok) {
        memcpy(value, bytes->data, sizeof(*value));
    }
    g_byte_array_unref(bytes);
    return ok;
}

static gboolean read_guest_string(uint32_t address, char *value, size_t size)
{
    size_t used = 0;

    while (used + 1 < size) {
        uint32_t current = address + used;
        size_t page_left = 0x1000 - (current & 0xfff);
        size_t chunk = MIN(MIN(size - used - 1, 32), page_left);
        GByteArray *bytes = g_byte_array_new();
        const uint8_t *nul;

        if (!read_guest(current, chunk, bytes)) {
            g_byte_array_unref(bytes);
            value[used] = 0;
            return FALSE;
        }
        nul = memchr(bytes->data, 0, chunk);
        if (nul) {
            size_t length = nul - bytes->data;

            memcpy(value + used, bytes->data, length);
            value[used + length] = 0;
            g_byte_array_unref(bytes);
            return TRUE;
        }
        memcpy(value + used, bytes->data, chunk);
        used += chunk;
        g_byte_array_unref(bytes);
    }
    value[size - 1] = 0;
    return FALSE;
}

static gboolean map_rva(const Qy8RenderModule *module, uint32_t rva,
                        size_t size, uint32_t *address)
{
    for (uint32_t i = 0; i < module->sections; i++) {
        uint64_t section = (uint64_t)module->o32 + i * 0x18;
        uint32_t vsize, section_rva, psize, data_va, flags;
        uint64_t offset;

        if (!read_guest_u32(section, &vsize) ||
            !read_guest_u32(section + 4, &section_rva) ||
            !read_guest_u32(section + 8, &psize) ||
            !read_guest_u32(section + 12, &data_va) ||
            !read_guest_u32(section + 20, &flags)) {
            continue;
        }
        if (rva < section_rva || (flags & O32_COMPRESSED) || !data_va) {
            continue;
        }
        offset = (uint64_t)rva - section_rva;
        if (offset < vsize && size <= vsize - offset && offset < psize &&
            size <= psize - offset) {
            uint64_t va = (uint64_t)data_va + offset;

            if (va <= UINT32_MAX) {
                *address = va;
                return TRUE;
            }
        }
    }
    return FALSE;
}

static Qy8RenderModule *find_module(uint32_t romhdr, const char *wanted)
{
    uint32_t count;

    if (!read_guest_u32(romhdr + 0x10, &count) || !count || count > 4096) {
        return NULL;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint64_t entry = (uint64_t)romhdr + 0x54 + i * 0x20;
        uint32_t name_va, e32, o32, sections;
        Qy8RenderModule *module;
        char name[96];

        if (!read_guest_u32(entry + 0x10, &name_va) ||
            !read_guest_u32(entry + 0x14, &e32) ||
            !read_guest_u32(entry + 0x18, &o32) ||
            !read_guest_string(name_va, name, sizeof(name)) ||
            g_ascii_strcasecmp(name, wanted)) {
            continue;
        }
        if (!read_guest_u32(e32, &sections)) {
            return NULL;
        }
        module = g_new0(Qy8RenderModule, 1);
        module->name = g_strdup(name);
        module->e32 = e32;
        module->o32 = o32;
        module->sections = sections & 0xffff;
        if (!read_guest_u32(e32 + 8, &module->vbase) ||
            !read_guest_u32(e32 + 0x14, &module->vsize) ||
            !read_guest_u32(e32 + 0x24, &module->export_rva) ||
            !read_guest_u32(e32 + 0x28, &module->export_size)) {
            g_free(module->name);
            g_free(module);
            return NULL;
        }
        return module;
    }
    return NULL;
}

Qy8RenderModule *qy8_render_module_by_name(GPtrArray *modules, const char *name)
{
    for (guint i = 0; i < modules->len; i++) {
        Qy8RenderModule *module = g_ptr_array_index(modules, i);

        if (!g_ascii_strcasecmp(module->name, name)) {
            return module;
        }
    }
    return NULL;
}

const char *qy8_render_export_module_name(const char *name)
{
    return g_str_has_prefix(name, "egl") ? "libEGL.dll" : "libGLESv2.dll";
}

Qy8RenderModule *qy8_render_module_for_pc(GPtrArray *modules, uint32_t pc)
{
    pc &= ~1u;
    for (guint i = 0; i < modules->len; i++) {
        Qy8RenderModule *module = g_ptr_array_index(modules, i);

        if (pc >= module->vbase &&
            (uint64_t)pc < (uint64_t)module->vbase + module->vsize) {
            return module;
        }
    }
    return NULL;
}

static gboolean modules_from_romhdr(uint32_t candidate, GPtrArray *modules)
{
    Qy8RenderModule *egl, *gles, *aui, *gdisubgl;

    egl = find_module(candidate, "libEGL.dll");
    gles = find_module(candidate, "libGLESv2.dll");
    aui = find_module(candidate, "auirtdll.dll");
    gdisubgl = find_module(candidate, "GdiSubGL.dll");
    if (!egl || !gles || !aui) {
        g_free(egl ? egl->name : NULL);
        g_free(egl);
        g_free(gles ? gles->name : NULL);
        g_free(gles);
        g_free(aui ? aui->name : NULL);
        g_free(aui);
        g_free(gdisubgl ? gdisubgl->name : NULL);
        g_free(gdisubgl);
        return FALSE;
    }
    g_ptr_array_add(modules, egl);
    g_ptr_array_add(modules, gles);
    g_ptr_array_add(modules, aui);
    if (gdisubgl) {
        g_ptr_array_add(modules, gdisubgl);
    }
    return TRUE;
}

static gboolean find_romhdr(uint32_t *romhdr, uint32_t *signature_addr,
                            GPtrArray *modules)
{
    for (uint32_t base = CE_KERNEL_START; base < CE_KERNEL_END;
         base += CE_KERNEL_STEP) {
        uint32_t signature, candidate, count, physfirst, physlast;

        if (!read_guest_u32((uint64_t)base + 0x40, &signature) ||
            signature != 0x43454345 ||
            !read_guest_u32((uint64_t)base + 0x44, &candidate) ||
            !read_guest_u32((uint64_t)candidate + 0x10, &count) || !count ||
            count > 4096 ||
            !read_guest_u32((uint64_t)candidate + 8, &physfirst) ||
            !read_guest_u32((uint64_t)candidate + 0xc, &physlast) ||
            physfirst >= physlast) {
            continue;
        }
        if (modules_from_romhdr(candidate, modules)) {
            *romhdr = candidate;
            *signature_addr = base + 0x40;
            error_report("clarion-qy8-render: active ROMHDR 0x%08x "
                         "signature at 0x%08x",
                         candidate, base + 0x40);
            return TRUE;
        }
    }
    return FALSE;
}

static gboolean map_loaded_rva(const Qy8RenderModule *module, uint32_t rva,
                               size_t size, uint32_t *address)
{
    uint64_t va = (uint64_t)module->vbase + rva;

    if (rva > module->vsize || size > module->vsize - rva ||
        va > UINT32_MAX) {
        return FALSE;
    }
    *address = va;
    return TRUE;
}

static gboolean map_export_rva(const Qy8RenderModule *module, uint32_t rva,
                               size_t size, uint32_t *address,
                               gboolean loaded)
{
    return loaded ? map_loaded_rva(module, rva, size, address)
                  : map_rva(module, rva, size, address);
}

static gboolean rva_range_valid(const Qy8RenderModule *module, uint32_t rva,
                                size_t size)
{
    return rva <= module->vsize && size <= module->vsize - rva;
}

static gboolean lookup_module_exports(
    const Qy8RenderModule *module, const char *const *names, size_t count,
    GHashTable *exports, gboolean loaded)
{
    uint32_t exp, nfunc, nname, af_rva, an_rva, ao_rva;
    uint32_t af, an, ao;
    GHashTable *name_ordinals;
    gboolean complete = TRUE;
    gboolean needed = FALSE;

    for (size_t i = 0; i < count; i++) {
        if (!g_ascii_strcasecmp(qy8_render_export_module_name(names[i]),
                                module->name) &&
            !qy8_render_export_by_name(exports, names[i])) {
            needed = TRUE;
            break;
        }
    }
    if (!needed) {
        return TRUE;
    }

    if (!map_export_rva(module, module->export_rva, 40, &exp, loaded) ||
        !read_guest_u32(exp + 20, &nfunc) ||
        !read_guest_u32(exp + 24, &nname) ||
        !read_guest_u32(exp + 28, &af_rva) ||
        !read_guest_u32(exp + 32, &an_rva) ||
        !read_guest_u32(exp + 36, &ao_rva) || !nfunc || nfunc > 65536 ||
        nname > nfunc ||
        !rva_range_valid(module, af_rva, (size_t)nfunc * sizeof(uint32_t)) ||
        !rva_range_valid(module, an_rva, (size_t)nname * sizeof(uint32_t)) ||
        !rva_range_valid(module, ao_rva, (size_t)nname * sizeof(uint16_t)) ||
        !map_export_rva(module, af_rva, (size_t)nfunc * sizeof(uint32_t), &af,
                        loaded) ||
        !map_export_rva(module, an_rva, (size_t)nname * sizeof(uint32_t), &an,
                        loaded) ||
        !map_export_rva(module, ao_rva, (size_t)nname * sizeof(uint16_t), &ao,
                        loaded)) {
        return FALSE;
    }

    name_ordinals = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (uint32_t i = 0; i < nname; i++) {
        uint32_t name_rva, name_va;
        uint16_t ordinal;
        char name[128];

        if (!read_guest_u32((uint64_t)an + i * sizeof(uint32_t), &name_rva) ||
            !rva_range_valid(module, name_rva, 1) ||
            !map_export_rva(module, name_rva, 1, &name_va, loaded)) {
            continue;
        }
        if (!read_guest_string(name_va, name, sizeof(name)) ||
            !read_guest_u16((uint64_t)ao + i * sizeof(uint16_t), &ordinal) ||
            ordinal >= nfunc || g_hash_table_contains(name_ordinals, name)) {
            continue;
        }
        g_hash_table_insert(name_ordinals, g_strdup(name),
                            GUINT_TO_POINTER((guint)ordinal + 1));
    }

    for (size_t i = 0; i < count; i++) {
        Qy8RenderExport *entry;
        gpointer ordinal_value;
        uint32_t rva = 0, entry_va = 0, word = 0;
        guint ordinal;

        if (g_ascii_strcasecmp(qy8_render_export_module_name(names[i]),
                               module->name) ||
            qy8_render_export_by_name(exports, names[i])) {
            continue;
        }
        ordinal_value = g_hash_table_lookup(name_ordinals, names[i]);
        if (!ordinal_value) {
            complete = FALSE;
            continue;
        }
        ordinal = GPOINTER_TO_UINT(ordinal_value) - 1;
        gboolean function_rva_valid =
            read_guest_u32((uint64_t)af + ordinal * sizeof(uint32_t), &rva) &&
            rva_range_valid(module, rva, sizeof(uint32_t));
        gboolean function_mapped = function_rva_valid &&
            map_export_rva(module, rva, sizeof(uint32_t), &entry_va, loaded);
        gboolean word_read = function_mapped && read_guest_u32(entry_va, &word);
        if (!function_rva_valid || !function_mapped) {
            complete = FALSE;
            continue;
        }
        entry = g_new0(Qy8RenderExport, 1);
        entry->name = names[i];
        entry->base = module->vbase;
        entry->rva = rva;
        entry->word = word;
        entry->word_valid = word_read;
        entry->index = i;
        entry->generation = catalog_generation;
        g_hash_table_insert(exports,
                            GUINT_TO_POINTER(entry->base + entry->rva), entry);
        if (!export_history) {
            export_history = g_ptr_array_new_with_free_func(g_free);
        }
        g_ptr_array_add(export_history, entry);
    }
    g_hash_table_unref(name_ordinals);
    return complete;
}

static void clear_modules(GPtrArray *modules)
{
    while (modules->len) {
        Qy8RenderModule *module = g_ptr_array_index(modules, modules->len - 1);

        g_ptr_array_set_size(modules, modules->len - 1);
        g_free(module->name);
        g_free(module);
    }
}

gboolean qy8_render_catalog_ensure(const char *const *names, size_t count,
                                   GHashTable *exports, GPtrArray *modules,
                                   uint64_t *generation)
{
    uint32_t romhdr = 0, signature_addr = 0, current_signature, current_romhdr;
    Qy8RenderModule *egl, *gles;
    gboolean complete = TRUE;

    if (active_signature &&
        read_guest_u32(active_signature, &current_signature) &&
        read_guest_u32((uint64_t)active_signature + 4, &current_romhdr) &&
        current_signature == 0x43454345 && current_romhdr == active_romhdr) {
        romhdr = active_romhdr;
        if (!modules->len && !modules_from_romhdr(romhdr, modules)) {
            catalog_complete = FALSE;
            if (generation) {
                *generation = catalog_generation;
            }
            return FALSE;
        }
        if (catalog_complete) {
            if (generation) {
                *generation = catalog_generation;
            }
            return TRUE;
        }
    } else {
        if (active_signature || active_romhdr) {
            g_hash_table_remove_all(exports);
            clear_modules(modules);
            active_signature = 0;
            active_romhdr = 0;
            catalog_complete = FALSE;
            catalog_generation++;
        }
        if (!find_romhdr(&romhdr, &signature_addr, modules)) {
            if (!no_romhdr_reported) {
                no_romhdr_reported = TRUE;
                error_report("clarion-qy8-render: active guest ROMHDR not "
                             "found; keeping existing image catalog path");
            }
            if (generation) {
                *generation = catalog_generation;
            }
            return FALSE;
        }
        active_signature = signature_addr;
        active_romhdr = romhdr;
        no_romhdr_reported = FALSE;
        catalog_generation++;
    }
    egl = qy8_render_module_by_name(modules, "libEGL.dll");
    gles = qy8_render_module_by_name(modules, "libGLESv2.dll");
    if (!egl || !gles) {
        clear_modules(modules);
        catalog_complete = FALSE;
        if (generation) {
            *generation = catalog_generation;
        }
        return FALSE;
    }
    gboolean egl_loaded =
        lookup_module_exports(egl, names, count, exports, TRUE);
    gboolean gles_loaded =
        lookup_module_exports(gles, names, count, exports, TRUE);
    complete = egl_loaded && gles_loaded;
    gboolean egl_image = FALSE, gles_image = FALSE;
    if (!complete) {
        egl_image = lookup_module_exports(egl, names, count, exports, FALSE);
        gles_image = lookup_module_exports(gles, names, count, exports, FALSE);
        complete = egl_image && gles_image;
    }
    if (!g_hash_table_size(exports) && !complete) {
        clear_modules(modules);
    }
    catalog_complete = complete && g_hash_table_size(exports) == count;
    if (generation) {
        *generation = catalog_generation;
    }
    return catalog_complete;
}

Qy8RenderExport *qy8_render_export_by_name(GHashTable *exports,
                                           const char *name)
{
    GHashTableIter iter;
    gpointer value;

    g_hash_table_iter_init(&iter, exports);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Qy8RenderExport *entry = value;

        if (!strcmp(entry->name, name)) {
            return entry;
        }
    }
    return NULL;
}

void qy8_render_catalog_cleanup(void)
{
    g_clear_pointer(&export_history, g_ptr_array_unref);
}
