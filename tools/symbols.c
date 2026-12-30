/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* Where Windows keeps its map of free pagefile pages changes between builds.
 * Microsoft publishes the names and offsets of these structures for debuggers;
 * this reads the few that are needed, by name. What comes out is still checked
 * against Windows' own count every time before it is used. */
#include "swap.h"
#include "symbols.h"
#include <dbghelp.h>
#include <winhttp.h>
#include <stdlib.h>
#include <wchar.h>

#define KEY L"SOFTWARE\\xram"
#define HOST L"msdl.microsoft.com"

typedef struct { DWORD time, size; wchar_t path[128]; } kernel_id;

/* From the kernel's file: which build, and the name of its symbols. */
static int read_kernel(kernel_id *k)
{
    wchar_t p[MAX_PATH];
    HANDLE f, m;
    const BYTE *b;
    int ok = 0;
    GetSystemDirectoryW(p, MAX_PATH);
    wcscat(p, L"\\ntoskrnl.exe");
    f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    m = CreateFileMappingW(f, NULL, PAGE_READONLY | SEC_IMAGE_NO_EXECUTE, 0, 0, NULL);
    b = m ? (const BYTE *)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (b) {
        const IMAGE_NT_HEADERS64 *h = (const IMAGE_NT_HEADERS64 *)(b + ((const IMAGE_DOS_HEADER *)b)->e_lfanew);
        IMAGE_DATA_DIRECTORY d = h->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
        const IMAGE_DEBUG_DIRECTORY *e = (const IMAGE_DEBUG_DIRECTORY *)(b + d.VirtualAddress);
        DWORD i;
        k->time = h->FileHeader.TimeDateStamp;
        k->size = h->OptionalHeader.SizeOfImage;
        for (i = 0; d.VirtualAddress && i < d.Size / sizeof *e && !ok; i++) {
            const struct { DWORD magic; GUID g; DWORD age; char name[1]; } *c = (const void *)(b + e[i].AddressOfRawData);
            if (e[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW || !e[i].AddressOfRawData || c->magic != 0x53445352 || strlen(c->name) > 32) continue;
            swprintf(k->path, 128, L"/download/symbols/%hs/%08X%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X%X/%hs", c->name, c->g.Data1, c->g.Data2, c->g.Data3, c->g.Data4[0], c->g.Data4[1],
                     c->g.Data4[2], c->g.Data4[3], c->g.Data4[4], c->g.Data4[5], c->g.Data4[6], c->g.Data4[7], c->age, c->name);
            ok = 1;
        }
        UnmapViewOfFile(b);
    }
    if (m) CloseHandle(m);
    CloseHandle(f);
    return ok;
}

static int download(const wchar_t *path, const wchar_t *file)
{
    HINTERNET s = WinHttpOpen(L"xram", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, NULL, NULL, 0), c = NULL, r = NULL;
    HANDLE f = CreateFileW(file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD status = 0, n = sizeof status, total = 0;
    static BYTE buf[65536];
    int ok = 0;
    if (s) c = WinHttpConnect(s, HOST, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (c) r = WinHttpOpenRequest(c, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (r && f != INVALID_HANDLE_VALUE && WinHttpSendRequest(r, NULL, 0, NULL, 0, 0, 0) && WinHttpReceiveResponse(r, NULL) &&
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &status, &n, NULL) && status == 200) {
        for (ok = 1; ok;) {
            DWORD w;
            if (!WinHttpReadData(r, buf, sizeof buf, &n)) ok = 0;
            else if (!n) break;
            else if (!WriteFile(f, buf, n, &w, NULL) || w != n || (total += n) > (64u << 20)) ok = 0;
        }
    }
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    if (s) WinHttpCloseHandle(s);
    return ok && total;
}

/* Offset of a field such as "Vp.NumberOfPagingFiles". bit: position of a bit
 * field, or NULL if it must not be one. */
static int field(HANDLE h, DWORD64 base, const char *type, const wchar_t *path, unsigned *offset, unsigned *bit)
{
    char mem[sizeof(SYMBOL_INFO) + 256] = { 0 };
    SYMBOL_INFO *s = (SYMBOL_INFO *)mem;
    DWORD id;
    s->SizeOfStruct = sizeof *s;
    s->MaxNameLen = 255;
    if (!SymGetTypeFromName(h, base, type, s)) return 0;
    id = s->TypeIndex;
    *offset = 0;
    while (path) {
        const wchar_t *dot = wcschr(path, L'.');
        size_t len = dot ? (size_t)(dot - path) : wcslen(path);
        DWORD n = 0, i, found = 0;
        TI_FINDCHILDREN_PARAMS *c;
        if (!SymGetTypeInfo(h, base, id, TI_GET_CHILDRENCOUNT, &n) || !n || n > 4096) return 0;
        c = (TI_FINDCHILDREN_PARAMS *)calloc(1, sizeof *c + n * sizeof(ULONG));
        if (!c) return 0;
        c->Count = n;
        if (SymGetTypeInfo(h, base, id, TI_FINDCHILDREN, c)) for (i = 0; i < n && !found; i++) {
            WCHAR *name = NULL;
            DWORD off = 0, pos = 0;
            if (!SymGetTypeInfo(h, base, c->ChildId[i], TI_GET_SYMNAME, &name) || !name) continue;
            if (wcslen(name) == len && !wcsncmp(name, path, len) && SymGetTypeInfo(h, base, c->ChildId[i], TI_GET_OFFSET, &off)) {
                *offset += off;
                if (!dot) {
                    int is_bit = SymGetTypeInfo(h, base, c->ChildId[i], TI_GET_BITPOSITION, &pos);
                    if (bit) *bit = pos;
                    if (!!bit != !!is_bit) { LocalFree(name); free(c); return 0; }
                }
                found = SymGetTypeInfo(h, base, c->ChildId[i], TI_GET_TYPEID, &id);
            }
            LocalFree(name);
        }
        free(c);
        if (!found) return 0;
        path = dot ? dot + 1 : NULL;
    }
    return 1;
}

static int read_layout(const wchar_t *pdb, xram_layout *l)
{
    const DWORD64 base = 0x10000000;
    HANDLE h = (HANDLE)(ULONG_PTR)0x7872;
    char mem[sizeof(SYMBOL_INFO) + 256] = { 0 };
    SYMBOL_INFO *s = (SYMBOL_INFO *)mem;
    unsigned o1 = 0, o2 = 0, o3 = 0, b1 = 0, b2 = 0, b3 = 0;
    int ok;
    s->SizeOfStruct = sizeof *s;
    s->MaxNameLen = 255;
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_EXACT_SYMBOLS);
    if (!SymInitializeW(h, L"", FALSE)) return 0;
    ok = SymLoadModuleExW(h, NULL, pdb, L"nt", base, l->image_size, NULL, 0) != 0 && SymFromName(h, "nt!MiSystemPartition", s);
    if (ok) l->partition = (unsigned)(s->Address - base);
    ok = ok && field(h, base, "_MI_PARTITION", L"Vp.NumberOfPagingFiles", &l->count, NULL) &&
         field(h, base, "_MI_PARTITION", L"Vp.PagingFile", &l->files, NULL) &&
         field(h, base, "_MMPAGING_FILE", L"Size", &l->size, NULL) && field(h, base, "_MMPAGING_FILE", L"FreeSpace", &l->free, NULL) &&
         field(h, base, "_MMPAGING_FILE", L"PageFileName", &l->name, NULL) && field(h, base, "_MMPAGING_FILE", L"Bitmaps", &l->bitmaps, NULL) &&
         field(h, base, "_MMPAGING_FILE", L"SpinLock", &l->lock, NULL) &&
         field(h, base, "_MMPAGING_FILE", L"WsSwapPagefile", &o1, &b1) && field(h, base, "_MMPAGING_FILE", L"VirtualStorePagefile", &o2, &b2) &&
         field(h, base, "_MMPAGING_FILE", L"SpecialPurposeMemory", &o3, &b3) &&
         field(h, base, "_MI_PAGING_FILE_SPACE_BITMAPS", L"AllocationBitmap", &l->allocated, NULL) &&
         field(h, base, "_MI_PAGING_FILE_SPACE_BITMAPS", L"ReservationBitmap", &l->reserved, NULL) &&
         o1 == o2 && o1 == o3 && b1 < 16 && b2 < 16 && b3 < 16;
    if (ok) { l->flags = o1; l->special = 1u << b1 | 1u << b2 | 1u << b3; }
    SymCleanup(h);
    return ok && layout_sane(l);
}

int layout_known(xram_layout *l)
{
    static const xram_layout table[] = { XRAM_LAYOUTS };
    kernel_id k;
    DWORD n = sizeof *l;
    int i;
    if (!read_kernel(&k)) return 0;
    for (i = 0; i < ARRAYSIZE(table); i++) if (table[i].time == k.time && table[i].image_size == k.size) { *l = table[i]; return 1; }
    return !RegGetValueW(HKEY_LOCAL_MACHINE, KEY, L"Layout", RRF_RT_REG_BINARY, NULL, l, &n) && n == sizeof *l &&
           l->time == k.time && l->image_size == k.size && layout_sane(l);
}

const wchar_t *layout_learn(const wchar_t *pdb, xram_layout *l)
{
    kernel_id k;
    wchar_t dir[MAX_PATH], tmp[MAX_PATH];
    const wchar_t *e = NULL;
    memset(l, 0, sizeof *l);
    if (!read_kernel(&k)) return L"the kernel's file does not name its symbols";
    l->time = k.time;
    l->image_size = k.size;
    if (!pdb) {
        GetTempPathW(MAX_PATH - 20, dir);
        swprintf(tmp, MAX_PATH, L"%sxram-%lu.pdb", dir, GetCurrentProcessId());
        if (!download(k.path, tmp)) e = L"the symbols could not be downloaded";
    }
    if (!e && !read_layout(pdb ? pdb : tmp, l)) e = L"the symbols do not contain what is needed: this build of Windows works differently";
    if (!pdb) DeleteFileW(tmp);
    if (!e && RegSetKeyValueW(HKEY_LOCAL_MACHINE, KEY, L"Layout", REG_BINARY, l, sizeof *l)) e = L"the result could not be saved";
    return e;
}
