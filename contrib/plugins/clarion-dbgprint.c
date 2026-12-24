/*
 * Print Windows CE debug strings emitted by Clarion guests.
 *
 * Load with -plugin libclarion-dbgprint.dylib,image=FILE[,out=FILE]. Image
 * paths may be repeated. A syms=FILE option can supply symbols manually.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <inttypes.h>
#include <glib.h>
#include <qemu-plugin.h>

#define E32_EXP 0x24
#define IMAGE_SCAN_LIMIT (128 * 1024 * 1024)

static const char *wanted[] = {
    "NKDbgPrintfW", "NKvDbgPrintfW", "OutputDebugStringW"
};

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

typedef struct {
    uint32_t addr;
    uint64_t generation;
    char *name;
} DbgSymbol;

static GHashTable *symbols;
static GHashTable *file_symbols;
static GPtrArray *symbol_storage;
static FILE *output;
static bool arm_target;
static GMutex output_lock;
static GMutex symbol_lock;
static struct qemu_plugin_register *reg_arg[4];
static struct qemu_plugin_register *reg_sp;
static struct qemu_plugin_register *reg_lr;
static uint32_t active_romhdr;
static uint32_t active_signature;
static uint64_t symbol_generation;
static uint64_t tb_count;
static bool active_scan_reported;

/* Windows CE kernel ROMHDR slots occupy this virtual address range. */
#define CE_KERNEL_START 0x80000000u
#define CE_KERNEL_END   0x90000000u
#define CE_KERNEL_STEP  0x00010000u
#define O32_COMPRESSED  0x2000u
#define CE_ROMHDR_SIGNATURE 0x43454345u
#define CE_SCAN_INTERVAL 4096u

typedef struct {
    const guint8 *data;
    gsize size;
    gsize base;
    uint32_t physfirst;
    gsize romhdr;
    uint32_t count;
} Xip;

typedef struct {
    uint32_t rva;
    uint32_t size;
    uint32_t dataptr;
    bool compressed;
} XipSection;

static bool image_u16(const guint8 *data, gsize size, gsize off,
                      uint16_t *value)
{
    if (off > size || size - off < 2) {
        return false;
    }
    *value = data[off] | ((uint16_t)data[off + 1] << 8);
    return true;
}

static bool image_u32(const guint8 *data, gsize size, gsize off,
                      uint32_t *value)
{
    if (off > size || size - off < 4) {
        return false;
    }
    *value = data[off] | ((uint32_t)data[off + 1] << 8) |
             ((uint32_t)data[off + 2] << 16) |
             ((uint32_t)data[off + 3] << 24);
    return true;
}

static bool xip_file_offset(const Xip *xip, uint32_t va, gsize *offset)
{
    uint64_t off = (uint64_t)va - xip->physfirst + xip->base;
    if (off >= xip->size) {
        return false;
    }
    *offset = off;
    return true;
}

static bool xip_rva_offset(const Xip *xip, const XipSection *sections,
                           size_t nsections, uint32_t rva, size_t length,
                           gsize *offset)
{
    for (size_t i = 0; i < nsections; i++) {
        uint64_t end = (uint64_t)rva + length;
        uint64_t sec_end = (uint64_t)sections[i].rva + sections[i].size;
        if (rva >= sections[i].rva && end <= sec_end &&
            !sections[i].compressed) {
            uint64_t dataptr = (uint64_t)sections[i].dataptr +
                               rva - sections[i].rva;
            if (dataptr > UINT32_MAX ||
                !xip_file_offset(xip, dataptr, offset) ||
                length > xip->size - *offset) {
                return false;
            }
            return true;
        }
    }
    return false;
}

static bool coredll_exports(const Xip *xip, uint32_t addresses[3])
{
    gsize toc = xip->romhdr + 0x54;
    for (uint32_t i = 0; i < xip->count; i++) {
        uint32_t name_va, e32_va, o32_va;
        gsize name_off, e32, o32;
        char *name;
        uint16_t nsections;
        XipSection *sections;
        uint32_t vbase, exp_rva;
        gsize exp;
        uint32_t nfunc, nname, funcs_rva, names_rva, ords_rva;
        gsize funcs, names, ords;
        char **export_names;
        bool found[3] = { false, false, false };
        bool valid = false;

        if (!image_u32(xip->data, xip->size, toc + i * 0x20 + 0x10,
                       &name_va) ||
            !xip_file_offset(xip, name_va, &name_off)) {
            continue;
        }
        name = g_strndup((const char *)xip->data + name_off,
                         strnlen((const char *)xip->data + name_off,
                                 xip->size - name_off));
        /* CE kernel debug-print exports are provided by coredll.dll. */
        if (g_ascii_strcasecmp(name, "coredll.dll")) {
            g_free(name);
            continue;
        }
        g_free(name);
        if (!image_u32(xip->data, xip->size, toc + i * 0x20 + 0x14,
                       &e32_va) ||
            !image_u32(xip->data, xip->size, toc + i * 0x20 + 0x18,
                       &o32_va) ||
            !xip_file_offset(xip, e32_va, &e32) ||
            !xip_file_offset(xip, o32_va, &o32) ||
            !image_u16(xip->data, xip->size, e32, &nsections) ||
            nsections > 96 || o32 > xip->size ||
            (size_t)nsections > (xip->size - o32) / 0x18 ||
            !image_u32(xip->data, xip->size, e32 + 8, &vbase) ||
            !image_u32(xip->data, xip->size, e32 + E32_EXP, &exp_rva)) {
            continue;
        }
        sections = g_new0(XipSection, nsections);
        for (uint16_t j = 0; j < nsections; j++) {
            uint32_t vsize, rva, psize, dataptr, flags;
            gsize sec = o32 + (gsize)j * 0x18;
            if (!image_u32(xip->data, xip->size, sec, &vsize) ||
                !image_u32(xip->data, xip->size, sec + 4, &rva) ||
                !image_u32(xip->data, xip->size, sec + 8, &psize) ||
                !image_u32(xip->data, xip->size, sec + 12, &dataptr) ||
                !image_u32(xip->data, xip->size, sec + 20, &flags)) {
                goto section_done;
            }
            sections[j] = (XipSection){ rva, psize, dataptr,
                                        !!(flags & O32_COMPRESSED) };
        }
        if (!xip_rva_offset(xip, sections, nsections, exp_rva, 40, &exp) ||
            !image_u32(xip->data, xip->size, exp + 20, &nfunc) ||
            !image_u32(xip->data, xip->size, exp + 24, &nname) ||
            !image_u32(xip->data, xip->size, exp + 28, &funcs_rva) ||
            !image_u32(xip->data, xip->size, exp + 32, &names_rva) ||
            !image_u32(xip->data, xip->size, exp + 36, &ords_rva) ||
            nfunc > 100000 || nname > 100000 ||
            !xip_rva_offset(xip, sections, nsections, funcs_rva,
                            (size_t)nfunc * 4, &funcs) ||
            !xip_rva_offset(xip, sections, nsections, names_rva,
                            (size_t)nname * 4, &names) ||
            !xip_rva_offset(xip, sections, nsections, ords_rva,
                            (size_t)nname * 2, &ords)) {
            goto section_done;
        }
        export_names = g_new0(char *, nfunc);
        for (uint32_t j = 0; j < nname; j++) {
            uint32_t nrva;
            uint16_t ordinal;
            gsize noff;
            if (!image_u32(xip->data, xip->size, names + (gsize)j * 4,
                           &nrva) ||
                !image_u16(xip->data, xip->size, ords + (gsize)j * 2,
                           &ordinal) || ordinal >= nfunc ||
                !xip_rva_offset(xip, sections, nsections, nrva, 1, &noff)) {
                continue;
            }
            export_names[ordinal] = g_strndup(
                (const char *)xip->data + noff,
                strnlen((const char *)xip->data + noff,
                        xip->size - noff));
        }
        for (uint32_t j = 0; j < nfunc; j++) {
            uint32_t rva;
            if (!export_names[j] ||
                !image_u32(xip->data, xip->size, funcs + (gsize)j * 4,
                           &rva) || !rva) {
                continue;
            }
            for (size_t k = 0; k < G_N_ELEMENTS(wanted); k++) {
                if (!strcmp(export_names[j], wanted[k])) {
                    addresses[k] = vbase + rva;
                    found[k] = true;
                }
            }
        }
        valid = found[0] && found[1] && found[2];
        for (uint32_t j = 0; j < nfunc; j++) {
            g_free(export_names[j]);
        }
        g_free(export_names);
section_done:
        g_free(sections);
        if (valid) {
            return true;
        }
    }
    return false;
}

static bool load_image_symbols(const char *path)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GMappedFile) mapped = NULL;
    const gchar *contents;
    gsize size;
    gsize scan_size;
    bool loaded = false;
    mapped = g_mapped_file_new(path, FALSE, &error);
    if (!mapped) {
        fprintf(stderr, "clarion-dbgprint: cannot map image %s: %s\n", path,
                error->message);
        return false;
    }
    contents = g_mapped_file_get_contents(mapped);
    size = g_mapped_file_get_length(mapped);
    scan_size = MIN(size, IMAGE_SCAN_LIMIT);
    fprintf(stderr, "clarion-dbgprint: scanning %s (%zu of %zu bytes)\n",
            path, scan_size, size);
    for (gsize marker = 0; marker + 4 <= scan_size; marker++) {
        Xip xip;
        uint32_t romhdr_va, physfirst32, count, physlast;
        bool valid = false;
        if (memcmp(contents + marker, "ECEC", 4) || marker < 0x40) {
            continue;
        }
        xip = (Xip){ (const guint8 *)contents, scan_size, marker - 0x40, 0,
                     0, 0 };
        if (!image_u32(xip.data, scan_size, xip.base + 0x44, &romhdr_va)) {
            continue;
        }
        for (uint64_t physfirst = 0x80000000; physfirst < 0x90000000;
             physfirst += 0x10000) {
            int64_t rh = (int64_t)(uint64_t)romhdr_va - physfirst + xip.base;
            if (rh < 0 || (uint64_t)rh > scan_size ||
                scan_size - rh < 0x100 ||
                !image_u32(xip.data, scan_size, rh + 8, &physfirst32) ||
                physfirst32 != physfirst ||
                !image_u32(xip.data, scan_size, rh + 0x10, &count) ||
                !count || count >= 2000 ||
                !image_u32(xip.data, scan_size, rh + 0xc, &physlast) ||
                physfirst >= physlast) {
                continue;
            }
            xip.physfirst = physfirst;
            xip.romhdr = rh;
            xip.count = count;
            valid = true;
            break;
        }
        if (valid) {
            uint32_t addresses[3] = { 0 };
            if (coredll_exports(&xip, addresses)) {
                for (size_t i = 0; i < G_N_ELEMENTS(wanted); i++) {
                    DbgSymbol *sym = g_new0(DbgSymbol, 1);
                    sym->addr = addresses[i];
                    sym->generation = symbol_generation;
                    sym->name = g_strdup(wanted[i]);
                    g_ptr_array_add(symbol_storage, sym);
                    g_hash_table_replace(symbols,
                                         GUINT_TO_POINTER(addresses[i]), sym);
                    g_hash_table_replace(file_symbols,
                                         GUINT_TO_POINTER(addresses[i]), sym);
                }
                loaded = true;
            }
        }
    }
    fprintf(stderr, "clarion-dbgprint: %s image %s\n",
            loaded ? "found symbols in" : "found no symbols in", path);
    return loaded;
}

static void free_symbol(gpointer value)
{
    DbgSymbol *sym = value;

    g_free(sym->name);
    g_free(sym);
}

static struct qemu_plugin_register *find_register(const char *name)
{
    g_autoptr(GArray) regs = qemu_plugin_get_registers();
    for (guint i = 0; i < regs->len; i++) {
        qemu_plugin_reg_descriptor *reg =
            &g_array_index(regs, qemu_plugin_reg_descriptor, i);
        if (!strcmp(reg->name, name)) {
            return reg->handle;
        }
    }
    return NULL;
}

static uint32_t read_reg(struct qemu_plugin_register *reg)
{
    g_autoptr(GByteArray) value = g_byte_array_new();
    uint32_t result = 0;
    if (qemu_plugin_read_register(reg, value) && value->len >= 4) {
        memcpy(&result, value->data, sizeof(result));
    }
    return result;
}

static bool read_guest(uint32_t addr, void *dst, size_t len)
{
    g_autoptr(GByteArray) value = g_byte_array_new();
    if (!addr || !len || !qemu_plugin_read_memory_vaddr(addr, value, len) ||
        value->len < len) {
        return false;
    }
    memcpy(dst, value->data, len);
    return true;
}

static uint32_t read_u32(uint32_t addr)
{
    uint32_t value = 0;
    read_guest(addr, &value, sizeof(value));
    return value;
}

static void read_wide(uint32_t addr, char *dst, size_t size)
{
    size_t i;
    for (i = 0; i + 1 < size; i++) {
        uint16_t ch = 0;
        if (!read_guest(addr + i * 2, &ch, sizeof(ch)) || !ch) {
            break;
        }
        dst[i] = ch < 0x80 ? (char)ch : '?';
    }
    dst[i] = '\0';
}

static void read_ascii(uint32_t addr, char *dst, size_t size)
{
    size_t i;
    for (i = 0; i + 1 < size; i++) {
        if (!read_guest(addr + i, &dst[i], 1) || !dst[i]) {
            break;
        }
    }
    dst[i] = '\0';
}

static bool read_guest_u16(uint32_t addr, uint16_t *value)
{
    uint8_t bytes[2];

    if (!read_guest(addr, bytes, sizeof(bytes))) {
        return false;
    }
    *value = bytes[0] | ((uint16_t)bytes[1] << 8);
    return true;
}

static bool add_u32(uint32_t base, uint32_t offset, uint32_t *result)
{
    uint64_t address = (uint64_t)base + offset;

    if (address > UINT32_MAX) {
        return false;
    }
    *result = address;
    return true;
}

static bool read_loaded_exports(uint32_t romhdr, uint32_t addresses[3])
{
    uint32_t count = read_u32(romhdr + 0x10);

    if (!count || count > 4096) {
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t entry, name_va, e32, vbase, vsize, exp_rva, exp_va;
        uint16_t sections;
        char name[96];

        if (!add_u32(romhdr, 0x54 + i * 0x20, &entry) ||
            !add_u32(entry, 0x10, &entry)) {
            return false;
        }
        name_va = read_u32(entry);
        e32 = read_u32(entry + 4);
        if (!name_va || !e32) {
            continue;
        }
        read_ascii(name_va, name, sizeof(name));
        /* CE kernel debug-print exports are provided by coredll.dll. */
        if (g_ascii_strcasecmp(name, "coredll.dll")) {
            continue;
        }
        if (!read_guest_u16(e32, &sections) || sections > 96 ||
            !add_u32(e32, 8, &entry)) {
            return false;
        }
        vbase = read_u32(entry);
        if (!add_u32(e32, 0x14, &entry)) {
            return false;
        }
        vsize = read_u32(entry);
        if (!add_u32(e32, E32_EXP, &entry)) {
            return false;
        }
        exp_rva = read_u32(entry);
        if (!vbase || !vsize || exp_rva > vsize || vsize - exp_rva < 40 ||
            !add_u32(vbase, exp_rva, &exp_va)) {
            return false;
        }

        uint32_t nfunc = read_u32(exp_va + 20);
        uint32_t nname = read_u32(exp_va + 24);
        uint32_t funcs_rva = read_u32(exp_va + 28);
        uint32_t names_rva = read_u32(exp_va + 32);
        uint32_t ords_rva = read_u32(exp_va + 36);
        uint64_t funcs_bytes = (uint64_t)nfunc * 4;
        uint64_t names_bytes = (uint64_t)nname * 4;
        uint64_t ords_bytes = (uint64_t)nname * 2;
        uint32_t funcs, names, ords;
        bool found[3] = { false, false, false };

        if (!nfunc || nfunc > 100000 || nname > nfunc ||
            funcs_bytes > vsize || names_bytes > vsize || ords_bytes > vsize ||
            funcs_rva > vsize - funcs_bytes ||
            names_rva > vsize - names_bytes || ords_rva > vsize - ords_bytes ||
            !add_u32(vbase, funcs_rva, &funcs) ||
            !add_u32(vbase, names_rva, &names) ||
            !add_u32(vbase, ords_rva, &ords)) {
            return false;
        }
        for (uint32_t j = 0; j < nname; j++) {
            uint32_t name_rva, name_addr, function_rva, function_addr;
            uint16_t ordinal;
            char export_name[128];

            name_rva = read_u32(names + j * 4);
            if (name_rva >= vsize || !add_u32(vbase, name_rva, &name_addr) ||
                !read_guest_u16(ords + j * 2, &ordinal) || ordinal >= nfunc) {
                continue;
            }
            read_ascii(name_addr, export_name, sizeof(export_name));
            for (size_t k = 0; k < G_N_ELEMENTS(wanted); k++) {
                if (found[k] || strcmp(export_name, wanted[k])) {
                    continue;
                }
                function_rva = read_u32(funcs + ordinal * 4);
                if (!function_rva || function_rva >= vsize ||
                    !add_u32(vbase, function_rva, &function_addr)) {
                    continue;
                }
                addresses[k] = function_addr;
                found[k] = true;
            }
            if (found[0] && found[1] && found[2]) {
                return true;
            }
        }
        return false;
    }
    return false;
}

static bool find_active_debug_symbols(uint32_t *signature_addr,
                                      uint32_t *romhdr,
                                      uint32_t addresses[3])
{
    for (uint32_t base = CE_KERNEL_START; base < CE_KERNEL_END;
         base += CE_KERNEL_STEP) {
        uint32_t candidate, count, physfirst, physlast;
        uint32_t signature_va;

        if (!add_u32(base, 0x40, &signature_va) ||
            read_u32(signature_va) != CE_ROMHDR_SIGNATURE ||
            !add_u32(base, 0x44, &candidate)) {
            continue;
        }
        candidate = read_u32(candidate);
        if (!candidate || !add_u32(candidate, 8, &signature_va)) {
            continue;
        }
        physfirst = read_u32(signature_va);
        if (!add_u32(candidate, 0xc, &signature_va)) {
            continue;
        }
        physlast = read_u32(signature_va);
        if (!add_u32(candidate, 0x10, &signature_va)) {
            continue;
        }
        count = read_u32(signature_va);
        if (!count || count > 4096 || physfirst >= physlast ||
            !read_loaded_exports(candidate, addresses)) {
            continue;
        }
        *signature_addr = base + 0x40;
        *romhdr = candidate;
        return true;
    }
    return false;
}

static void replace_symbols_from_guest(uint32_t signature_addr,
                                       uint32_t romhdr,
                                       const uint32_t addresses[3])
{
    bool changed = false;

    g_mutex_lock(&symbol_lock);
    for (size_t i = 0; i < G_N_ELEMENTS(wanted); i++) {
        DbgSymbol *old = g_hash_table_lookup(
            symbols, GUINT_TO_POINTER(addresses[i]));
        if (!old || strcmp(old->name, wanted[i])) {
            changed = true;
            break;
        }
    }
    if (signature_addr != active_signature || romhdr != active_romhdr) {
        changed = true;
    }
    active_signature = signature_addr;
    active_romhdr = romhdr;
    if (changed) {
        symbol_generation++;
        g_hash_table_remove_all(symbols);
        for (size_t i = 0; i < G_N_ELEMENTS(wanted); i++) {
            DbgSymbol *sym = g_new0(DbgSymbol, 1);
            sym->addr = addresses[i];
            sym->generation = symbol_generation;
            sym->name = g_strdup(wanted[i]);
            g_ptr_array_add(symbol_storage, sym);
            g_hash_table_insert(symbols, GUINT_TO_POINTER(sym->addr), sym);
        }
    }
    g_mutex_unlock(&symbol_lock);
    if (changed) {
        qemu_plugin_request_tb_flush();
        fprintf(stderr,
                "clarion-dbgprint: active guest ROMHDR %08" PRIx32
                " at signature %08" PRIx32 " (generation %" PRIu64 ")\n",
                romhdr, signature_addr, symbol_generation);
        for (size_t i = 0; i < G_N_ELEMENTS(wanted); i++) {
            fprintf(stderr, "clarion-dbgprint: active %s at %08" PRIx32 "\n",
                    wanted[i], addresses[i]);
        }
    }
}

static void replace_symbols_from_images(void)
{
    GHashTableIter iter;
    gpointer value;

    g_mutex_lock(&symbol_lock);
    symbol_generation++;
    g_hash_table_remove_all(symbols);
    g_hash_table_iter_init(&iter, file_symbols);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        const DbgSymbol *image_sym = value;
        DbgSymbol *sym = g_new0(DbgSymbol, 1);

        sym->addr = image_sym->addr;
        sym->generation = symbol_generation;
        sym->name = g_strdup(image_sym->name);
        g_ptr_array_add(symbol_storage, sym);
        g_hash_table_insert(symbols, GUINT_TO_POINTER(sym->addr), sym);
    }
    active_signature = 0;
    active_romhdr = 0;
    g_mutex_unlock(&symbol_lock);
    qemu_plugin_request_tb_flush();
    fprintf(stderr,
            "clarion-dbgprint: active guest ROMHDR unavailable; "
            "restored image symbols\n");
}

static void refresh_active_symbols(uint32_t pc)
{
    uint32_t signature_addr, romhdr, addresses[3] = { 0 };

    if ((tb_count++ % 256) != 0) {
        return;
    }
    if (active_romhdr) {
        uint32_t signature = read_u32(active_signature);
        uint32_t current = read_u32(active_signature + 4);
        if (signature == CE_ROMHDR_SIGNATURE && current == active_romhdr) {
            return;
        }
    } else if (pc < CE_KERNEL_START || pc >= CE_KERNEL_END) {
        return;
    }
    if (find_active_debug_symbols(&signature_addr, &romhdr, addresses)) {
        replace_symbols_from_guest(signature_addr, romhdr, addresses);
        active_scan_reported = false;
    } else if (!active_scan_reported) {
        active_scan_reported = true;
        fprintf(stderr,
                "clarion-dbgprint: active guest ROMHDR not found; "
                "keeping image symbols\n");
        if (active_romhdr) {
            replace_symbols_from_images();
        }
    }
}

typedef struct {
    const uint32_t *regs;
    unsigned int count;
    unsigned int index;
    uint32_t stack;
} ArgIter;

static uint32_t next_arg(ArgIter *it)
{
    if (it->index < it->count) {
        return it->regs[it->index++];
    }
    uint32_t value = read_u32(it->stack);
    it->stack += sizeof(value);
    return value;
}

static void format_message(uint32_t fmt_addr, ArgIter *args, GString *message)
{
    char fmt[512];
    read_wide(fmt_addr, fmt, sizeof(fmt));
    for (const char *p = fmt; *p; p++) {
        char buf[256], spec[16];
        size_t n = 0;
        if (*p != '%') {
            g_string_append_c(message, *p);
            continue;
        }
        spec[n++] = *p++;
        while (*p && strchr("-+ #0123456789.lhwI", *p) && n < 12) {
            if (*p != 'l' && *p != 'h' && *p != 'w' && *p != 'I') {
                spec[n++] = *p;
            }
            p++;
        }
        if (!*p) {
            break;
        }
        switch (*p) {
        case '%':
            g_string_append_c(message, '%');
            break;
        case 's':
            read_wide(next_arg(args), buf, sizeof(buf));
            g_string_append(message, buf);
            break;
        case 'S':
            read_ascii(next_arg(args), buf, sizeof(buf));
            g_string_append(message, buf);
            break;
        case 'c':
        case 'C':
            g_string_append_c(message, (char)next_arg(args));
            break;
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'o':
        case 'p':
            spec[n++] = *p == 'p' ? 'x' : *p;
            spec[n] = '\0';
            snprintf(buf, sizeof(buf), spec, next_arg(args));
            g_string_append(message, buf);
            break;
        default:
            g_string_append_c(message, *p);
            break;
        }
    }
}

/*
 * NKDbgPrintfW forwards to NKvDbgPrintfW a few instructions after its entry.
 * Skip calls returning that close to a hooked entry so each message is
 * printed once.
 */
#define NESTED_CALL_WINDOW 0x40

static bool called_from_hook(uint32_t lr)
{
    GHashTableIter iter;
    gpointer key;

    lr &= ~1u;
    g_hash_table_iter_init(&iter, symbols);
    while (g_hash_table_iter_next(&iter, &key, NULL)) {
        if (lr - GPOINTER_TO_UINT(key) < NESTED_CALL_WINDOW) {
            return true;
        }
    }
    return false;
}

/*
 * A card can hold several XIP copies of coredll.dll. An entry of an inactive
 * copy may fall a few instructions into the same function of the active one,
 * even inside a loop, so one call can reach several hooks with the same
 * return address. Compare each hit with the entry the call started at.
 */
static bool same_call_as_last(uint32_t addr, uint32_t lr)
{
    static uint32_t entry_addr, entry_lr;

    if (lr == entry_lr && addr - entry_addr - 1 < NESTED_CALL_WINDOW) {
        return true;
    }
    entry_addr = addr;
    entry_lr = lr;
    return false;
}

static void print_debug(unsigned int vcpu_index, void *userdata)
{
    DbgSymbol *sym = userdata;
    uint32_t args[4] = { 0 }, sp, lr, fmt_addr;
    bool skip;
    g_autoptr(GString) message = g_string_new(NULL);
    (void)vcpu_index;
    for (unsigned int i = 0; i < 4; i++) {
        args[i] = read_reg(reg_arg[i]);
    }
    sp = read_reg(reg_sp);
    lr = read_reg(reg_lr);
    g_mutex_lock(&symbol_lock);
    if (sym->generation != symbol_generation || called_from_hook(lr)) {
        g_mutex_unlock(&symbol_lock);
        return;
    }
    g_mutex_unlock(&symbol_lock);
    g_mutex_lock(&output_lock);
    skip = same_call_as_last(sym->addr, lr);
    g_mutex_unlock(&output_lock);
    if (skip) {
        return;
    }
    if (!strcmp(sym->name, "OutputDebugStringW")) {
        char text[512];
        read_wide(args[0], text, sizeof(text));
        g_string_assign(message, text);
    } else {
        ArgIter iter;
        fmt_addr = args[0];
        if (!strcmp(sym->name, "NKvDbgPrintfW")) {
            iter = (ArgIter){ NULL, 0, 0, args[1] };
        } else if (arm_target) {
            iter = (ArgIter){ args + 1, 3, 0, sp };
        } else {
            iter = (ArgIter){ args + 1, 3, 0, sp + 16 };
        }
        format_message(fmt_addr, &iter, message);
    }
    while (message->len && (message->str[message->len - 1] == '\n' ||
                            message->str[message->len - 1] == '\r')) {
        g_string_truncate(message, message->len - 1);
    }
    if (message->len) {
        g_mutex_lock(&output_lock);
        fprintf(output, "DBG %08" PRIx32 " %s\n", lr, message->str);
        fflush(output);
        g_mutex_unlock(&output_lock);
    }
}

static void vcpu_init(unsigned int vcpu_index, void *data)
{
    (void)vcpu_index;
    (void)data;
    for (unsigned int i = 0; i < 4; i++) {
        char name[16];
        if (arm_target) {
            snprintf(name, sizeof(name), "r%u", i);
        } else {
            snprintf(name, sizeof(name), "r%u", i + 4);
        }
        reg_arg[i] = find_register(name);
    }
    reg_sp = find_register(arm_target ? "sp" : "r15");
    reg_lr = find_register(arm_target ? "lr" : "pr");
}

static void tb_trans(struct qemu_plugin_tb *tb, void *userdata)
{
    (void)userdata;
    refresh_active_symbols((uint32_t)qemu_plugin_tb_vaddr(tb));
    size_t n = qemu_plugin_tb_n_insns(tb);
    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        g_mutex_lock(&symbol_lock);
        DbgSymbol *sym = g_hash_table_lookup(
            symbols, GUINT_TO_POINTER((uint32_t)qemu_plugin_insn_vaddr(insn)));
        if (sym) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, print_debug,
                                                   QEMU_PLUGIN_CB_R_REGS, sym);
        }
        g_mutex_unlock(&symbol_lock);
    }
}

static bool load_symbols(const char *path)
{
    g_autofree char *contents = NULL;
    g_auto(GStrv) lines = NULL;
    if (!g_file_get_contents(path, &contents, NULL, NULL)) {
        return false;
    }
    lines = g_strsplit(contents, "\n", -1);
    for (size_t i = 0; lines[i]; i++) {
        uint32_t addr;
        char name[128];
        if (sscanf(lines[i], "%" SCNx32 " %127s", &addr, name) != 2) {
            continue;
        }
        DbgSymbol *sym = g_new0(DbgSymbol, 1);
        sym->addr = addr;
        sym->name = g_strdup(name);
        g_hash_table_insert(symbols, GUINT_TO_POINTER(addr), sym);
    }
    return g_hash_table_size(symbols) > 0;
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id,
                                           const qemu_info_t *info, int argc,
                                           char **argv)
{
    g_autofree char *sym_path = NULL;
    g_autofree char *out_path = NULL;
    GPtrArray *images = g_ptr_array_new_with_free_func(g_free);
    if (!strcmp(info->target_name, "arm")) {
        arm_target = true;
    } else if (!strcmp(info->target_name, "sh4")) {
        arm_target = false;
    } else {
        fprintf(stderr, "clarion-dbgprint: unsupported target %s\n",
                info->target_name);
        return -1;
    }
    for (int i = 0; i < argc; i++) {
        g_auto(GStrv) option = g_strsplit(argv[i], "=", 2);
        if (!option[1]) {
            return -1;
        }
        if (!strcmp(option[0], "syms")) {
            g_free(sym_path);
            sym_path = g_strdup(option[1]);
        } else if (!strcmp(option[0], "out")) {
            g_free(out_path);
            out_path = g_strdup(option[1]);
        } else if (!strcmp(option[0], "image")) {
            g_ptr_array_add(images, g_strdup(option[1]));
        } else {
            fprintf(stderr, "clarion-dbgprint: unknown option %s\n", option[0]);
            return -1;
        }
    }
    symbols = g_hash_table_new(g_direct_hash, g_direct_equal);
    file_symbols = g_hash_table_new(g_direct_hash, g_direct_equal);
    symbol_storage = g_ptr_array_new_with_free_func(free_symbol);
    if ((sym_path && !load_symbols(sym_path))) {
        fprintf(stderr, "clarion-dbgprint: cannot load symbols from %s\n",
                sym_path);
        return -1;
    }
    for (guint i = 0; i < images->len; i++) {
        load_image_symbols(g_ptr_array_index(images, i));
    }
    if (!g_hash_table_size(symbols)) {
        fprintf(stderr, "clarion-dbgprint: no file symbols; scanning active "
                "guest ROMHDR\n");
    }
    {
        GHashTableIter iter;
        gpointer value;
        g_hash_table_iter_init(&iter, symbols);
        while (g_hash_table_iter_next(&iter, NULL, &value)) {
            DbgSymbol *sym = value;
            fprintf(stderr, "clarion-dbgprint: %s at %08" PRIx32 "\n",
                    sym->name, sym->addr);
        }
    }
    g_ptr_array_free(images, TRUE);
    output = out_path ? fopen(out_path, "a") : stderr;
    if (!output) {
        fprintf(stderr, "clarion-dbgprint: cannot open output file\n");
        return -1;
    }
    setvbuf(output, NULL, _IOLBF, 0);
    {
        time_t now = time(NULL);
        struct tm host_time;
        char timestamp[32];

        if (localtime_r(&now, &host_time) &&
            strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S %z",
                     &host_time)) {
            fprintf(output, "\n===== QEMU start: host %s =====\n", timestamp);
        } else {
            fprintf(output, "\n===== QEMU start: host time unavailable "
                    "=====\n");
        }
    }
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init, NULL);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans, NULL);
    return 0;
}
