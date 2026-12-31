/*
 * qbuszipshim - minimal "compressed folder" support for Shell.Application under Wine.
 *
 * Wine (up to at least 12.0-rc1, vanilla and staging) cannot open a .zip as a shell
 * folder (Shell.NameSpace("x.zip") returns Nothing) and Folder.CopyHere is an
 * E_NOTIMPL stub (WineHQ bug 17368).  Programs that zip/unzip with the classic
 * script idiom
 *
 *     Set sh = CreateObject("Shell.Application")
 *     sh.NameSpace(zipFile).CopyHere srcFile          ' zip
 *     For Each it In sh.NameSpace(zipFile).Items       ' unzip
 *         sh.NameSpace(destDir).CopyHere it
 *
 * therefore fail.  This DLL registers itself as the "Shell.Application" ProgID,
 * creates Wine's real Shell object and forwards every call to it, except:
 *
 *   Shell.NameSpace(<existing .zip file>)  -> our own zip Folder object
 *   Shell.NameSpace(<anything else>)       -> Wine's Folder, wrapped so that
 *                                             CopyHere works
 *   ZipFolder.CopyHere(path | FolderItem)  -> add file/folder to the zip (deflate)
 *   ZipFolder.Items / FolderItems / FolderItem (Name, Path, Size, IsFolder, ...)
 *   Folder.CopyHere(path | FolderItem | zip item) -> copy / extract into the folder
 *
 * It also registers as "MSXML2.ServerXMLHTTP", which Qbus uses for its online
 * features.  Wine's implementation can send requests, but setOption is an E_NOTIMPL
 * stub (VB error 445), and Microsoft's msxml3 doesn't work on Wine's winhttp at all.
 * The wrapper forwards everything to Wine's object and lets setOption succeed.
 *
 * Zip handling uses miniz (MIT licence).  All file I/O uses wide-char Win32 APIs.
 */
#define COBJMACROS
#define _WIN32_WINNT 0x0600
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ole2.h>
#include <oleauto.h>
#include <shellapi.h>
#include <wchar.h>
#include "miniz.h"

/* {5A1C0E2B-7D3F-4C1A-9B8E-51B0C2A73170} - our CLSID */
static const CLSID CLSID_ZipShim =
    { 0x5a1c0e2b, 0x7d3f, 0x4c1a, { 0x9b, 0x8e, 0x51, 0xb0, 0xc2, 0xa7, 0x31, 0x70 } };
static const WCHAR CLSID_ZipShim_str[] = L"{5A1C0E2B-7D3F-4C1A-9B8E-51B0C2A73170}";
/* Wine/Windows real Shell.Application: {13709620-C279-11CE-A49E-444553540000} */
static const CLSID CLSID_RealShell =
    { 0x13709620, 0xc279, 0x11ce, { 0xa4, 0x9e, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
static const WCHAR CLSID_RealShell_str[] = L"{13709620-C279-11CE-A49E-444553540000}";
/* {5A1C0E2D-7D3F-4C1A-9B8E-51B0C2A73170} - our ServerXMLHTTP wrapper */
static const CLSID CLSID_HttpShim =
    { 0x5a1c0e2d, 0x7d3f, 0x4c1a, { 0x9b, 0x8e, 0x51, 0xb0, 0xc2, 0xa7, 0x31, 0x70 } };
static const WCHAR CLSID_HttpShim_str[] = L"{5A1C0E2D-7D3F-4C1A-9B8E-51B0C2A73170}";
/* Wine/Windows real MSXML2.ServerXMLHTTP: {AFBA6B42-5692-48EA-8141-DC517DCF0EF1} */
static const CLSID CLSID_RealHttp =
    { 0xafba6b42, 0x5692, 0x48ea, { 0x81, 0x41, 0xdc, 0x51, 0x7d, 0xcf, 0x0e, 0xf1 } };
static const WCHAR CLSID_RealHttp_str[] = L"{AFBA6B42-5692-48EA-8141-DC517DCF0EF1}";
/* private IID used to recognise our own zip FolderItem objects */
static const IID IID_ZipShimItem =
    { 0x5a1c0e2c, 0x7d3f, 0x4c1a, { 0x9b, 0x8e, 0x51, 0xb0, 0xc2, 0xa7, 0x31, 0x71 } };

static HINSTANCE g_hinst;
static LONG g_objects, g_locks;

/* ------------------------------------------------------------------------- */
/* small helpers                                                             */
/* ------------------------------------------------------------------------- */

static void *xalloc(size_t n) { return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n); }
static void xfree(void *p) { if (p) HeapFree(GetProcessHeap(), 0, p); }

static WCHAR *wdup(const WCHAR *s)
{
    size_t n = wcslen(s) + 1;
    WCHAR *r = xalloc(n * sizeof(WCHAR));
    if (r) memcpy(r, s, n * sizeof(WCHAR));
    return r;
}

static char *w2u(const WCHAR *s)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, NULL, 0, NULL, NULL);
    char *r = xalloc(n ? n : 1);
    if (r && n) WideCharToMultiByte(CP_UTF8, 0, s, -1, r, n, NULL, NULL);
    return r;
}

/* zip entry names: UTF-8 if flagged, otherwise OEM code page (what Windows writes) */
static WCHAR *zipname2w(const char *s, BOOL utf8)
{
    UINT cp = utf8 ? CP_UTF8 : CP_OEMCP;
    int n = MultiByteToWideChar(cp, 0, s, -1, NULL, 0);
    WCHAR *r = xalloc((n ? n : 1) * sizeof(WCHAR));
    if (r && n) MultiByteToWideChar(cp, 0, s, -1, r, n);
    return r;
}

static BOOL is_dir(const WCHAR *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static BOOL is_file(const WCHAR *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static BOOL ends_with_ci(const WCHAR *s, const WCHAR *suffix)
{
    size_t a = wcslen(s), b = wcslen(suffix);
    return a >= b && !_wcsicmp(s + a - b, suffix);
}

static const WCHAR *base_name(const WCHAR *p)
{
    const WCHAR *r = p;
    for (; *p; p++) if (*p == '\\' || *p == '/') r = p + 1;
    return r;
}

/* join a and b with a single backslash */
static WCHAR *path_join(const WCHAR *a, const WCHAR *b)
{
    size_t la = wcslen(a), lb = wcslen(b);
    WCHAR *r = xalloc((la + lb + 2) * sizeof(WCHAR));
    if (!r) return NULL;
    memcpy(r, a, la * sizeof(WCHAR));
    while (la && (r[la - 1] == '\\' || r[la - 1] == '/')) la--;
    r[la++] = '\\';
    memcpy(r + la, b, (lb + 1) * sizeof(WCHAR));
    return r;
}

static void strip_trailing_slashes(WCHAR *p)
{
    size_t n = wcslen(p);
    while (n > 3 && (p[n - 1] == '\\' || p[n - 1] == '/')) p[--n] = 0;
}

static BOOL read_whole_file(const WCHAR *path, void **data, size_t *size, FILETIME *mtime)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER sz;
    DWORD got;
    BYTE *buf;
    size_t off = 0;

    if (h == INVALID_HANDLE_VALUE) return FALSE;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart > 0x7fffffff) { CloseHandle(h); return FALSE; }
    if (mtime) GetFileTime(h, NULL, NULL, mtime);
    buf = xalloc((size_t)sz.QuadPart + 1);
    if (!buf) { CloseHandle(h); return FALSE; }
    while (off < (size_t)sz.QuadPart)
    {
        if (!ReadFile(h, buf + off, (DWORD)((size_t)sz.QuadPart - off), &got, NULL) || !got) break;
        off += got;
    }
    CloseHandle(h);
    if (off != (size_t)sz.QuadPart) { xfree(buf); return FALSE; }
    *data = buf;
    *size = off;
    return TRUE;
}

static BOOL write_whole_file(const WCHAR *path, const void *data, size_t size, const FILETIME *mtime)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    size_t off = 0;
    DWORD put;
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    while (off < size)
    {
        DWORD chunk = (DWORD)min(size - off, (size_t)0x40000000);
        if (!WriteFile(h, (const BYTE *)data + off, chunk, &put, NULL) || !put) break;
        off += put;
    }
    if (mtime) SetFileTime(h, NULL, NULL, mtime);
    CloseHandle(h);
    return off == size;
}

static time_t filetime_to_time_t(const FILETIME *ft)
{
    ULARGE_INTEGER u;
    u.LowPart = ft->dwLowDateTime;
    u.HighPart = ft->dwHighDateTime;
    return (time_t)((u.QuadPart - 116444736000000000ULL) / 10000000ULL);
}

static void time_t_to_filetime(time_t t, FILETIME *ft)
{
    ULARGE_INTEGER u;
    u.QuadPart = (ULONGLONG)t * 10000000ULL + 116444736000000000ULL;
    ft->dwLowDateTime = u.LowPart;
    ft->dwHighDateTime = u.HighPart;
}

static BOOL mkdirs(const WCHAR *path)
{
    WCHAR *tmp = wdup(path), *p;
    if (!tmp) return FALSE;
    for (p = tmp; *p; p++)
    {
        if ((*p == '\\' || *p == '/') && p > tmp && p[-1] != ':')
        {
            WCHAR c = *p;
            *p = 0;
            CreateDirectoryW(tmp, NULL);
            *p = c;
        }
    }
    CreateDirectoryW(tmp, NULL);
    xfree(tmp);
    return is_dir(path);
}

/* Return a copy of the argument with VT_BYREF removed (VB6 passes byref variants). */
static HRESULT arg_deref(const VARIANT *in, VARIANT *out)
{
    VariantInit(out);
    return VariantCopyInd(out, (VARIANT *)in);
}

static BOOL is_missing(const VARIANT *v)
{
    return !v || (V_VT(v) == VT_ERROR && V_ERROR(v) == DISP_E_PARAMNOTFOUND) || V_VT(v) == VT_EMPTY;
}

/* get a string property from an arbitrary IDispatch (e.g. FolderItem.Path) */
static BSTR disp_get_string(IDispatch *d, const WCHAR *name)
{
    DISPID id;
    LPOLESTR n = (LPOLESTR)name;
    DISPPARAMS dp = { NULL, NULL, 0, 0 };
    VARIANT r;
    if (FAILED(IDispatch_GetIDsOfNames(d, &IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id))) return NULL;
    VariantInit(&r);
    if (FAILED(IDispatch_Invoke(d, id, &IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYGET, &dp, &r, NULL, NULL)))
        return NULL;
    if (V_VT(&r) != VT_BSTR && FAILED(VariantChangeType(&r, &r, 0, VT_BSTR))) { VariantClear(&r); return NULL; }
    return V_BSTR(&r);
}

/* ------------------------------------------------------------------------- */
/* zip archive helpers                                                       */
/* ------------------------------------------------------------------------- */

typedef struct
{
    void *data;
    size_t size;
    mz_zip_archive zip;
    BOOL open;
} zipfile_t;

static BOOL zip_open_read(const WCHAR *path, zipfile_t *z)
{
    memset(z, 0, sizeof(*z));
    if (!read_whole_file(path, &z->data, &z->size, NULL)) return FALSE;
    if (!mz_zip_reader_init_mem(&z->zip, z->data, z->size, 0)) { xfree(z->data); z->data = NULL; return FALSE; }
    z->open = TRUE;
    return TRUE;
}

static void zip_close(zipfile_t *z)
{
    if (z->open) mz_zip_reader_end(&z->zip);
    xfree(z->data);
    memset(z, 0, sizeof(*z));
}

static WCHAR *zip_entry_name(mz_zip_archive *za, mz_uint i)
{
    mz_zip_archive_file_stat st;
    WCHAR *w, *p;
    if (!mz_zip_reader_file_stat(za, i, &st)) return NULL;
    w = zipname2w(st.m_filename, (st.m_bit_flag & (1 << 11)) != 0);
    if (w) for (p = w; *p; p++) if (*p == '\\') *p = '/';
    return w;
}

/* list of files to add: absolute source path + name inside archive ('/' separated) */
typedef struct { WCHAR *src; WCHAR *name; BOOL dir; } addent_t;
typedef struct { addent_t *v; size_t n, cap; } addlist_t;

static void addlist_push(addlist_t *l, const WCHAR *src, const WCHAR *name, BOOL dir)
{
    if (l->n == l->cap)
    {
        size_t cap = l->cap ? l->cap * 2 : 16;
        addent_t *nv = xalloc(cap * sizeof(*nv));
        if (!nv) return;
        if (l->v) { memcpy(nv, l->v, l->n * sizeof(*nv)); xfree(l->v); }
        l->v = nv;
        l->cap = cap;
    }
    l->v[l->n].src = wdup(src);
    l->v[l->n].name = wdup(name);
    l->v[l->n].dir = dir;
    l->n++;
}

static void addlist_free(addlist_t *l)
{
    size_t i;
    for (i = 0; i < l->n; i++) { xfree(l->v[i].src); xfree(l->v[i].name); }
    xfree(l->v);
    memset(l, 0, sizeof(*l));
}

static void collect_tree(addlist_t *l, const WCHAR *src, const WCHAR *name)
{
    WIN32_FIND_DATAW fd;
    WCHAR *pattern = path_join(src, L"*");
    HANDLE h;
    BOOL any = FALSE;

    if (!pattern) return;
    h = FindFirstFileW(pattern, &fd);
    xfree(pattern);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            WCHAR *csrc, *cname;
            size_t ln;
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            any = TRUE;
            csrc = path_join(src, fd.cFileName);
            ln = wcslen(name) + wcslen(fd.cFileName) + 2;
            cname = xalloc(ln * sizeof(WCHAR));
            if (csrc && cname)
            {
                swprintf(cname, ln, L"%ls/%ls", name, fd.cFileName);
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) collect_tree(l, csrc, cname);
                else addlist_push(l, csrc, cname, FALSE);
            }
            xfree(csrc);
            xfree(cname);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (!any) addlist_push(l, src, name, TRUE); /* keep empty directories */
}

/* add a source path (file, directory or wildcard) under prefix ('' or 'sub/dir') */
static void collect_source(addlist_t *l, const WCHAR *src)
{
    WCHAR *s = wdup(src);
    if (!s) return;
    strip_trailing_slashes(s);
    if (wcschr(base_name(s), '*') || wcschr(base_name(s), '?'))
    {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(s, &fd);
        WCHAR *dir = wdup(s);
        if (dir) ((WCHAR *)base_name(dir))[0] = 0;
        if (h != INVALID_HANDLE_VALUE && dir)
        {
            do
            {
                WCHAR *full;
                if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
                full = path_join(dir, fd.cFileName);
                if (full)
                {
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) collect_tree(l, full, fd.cFileName);
                    else addlist_push(l, full, fd.cFileName, FALSE);
                }
                xfree(full);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        xfree(dir);
    }
    else if (is_dir(s)) collect_tree(l, s, base_name(s));
    else if (is_file(s)) addlist_push(l, s, base_name(s), FALSE);
    xfree(s);
}

static BOOL name_in_list(const addlist_t *l, const WCHAR *name)
{
    size_t i, n;
    for (i = 0; i < l->n; i++)
    {
        if (!_wcsicmp(l->v[i].name, name)) return TRUE;
        /* replacing a folder replaces everything below it */
        n = wcslen(l->v[i].name);
        if (!_wcsnicmp(l->v[i].name, name, n) && name[n] == '/') return TRUE;
    }
    return FALSE;
}

/* Rewrite the zip at zippath: keep existing entries (except replaced ones) + add list. */
static HRESULT zip_add(const WCHAR *zippath, const addlist_t *add)
{
    zipfile_t in;
    BOOL have_in = FALSE;
    mz_zip_archive out;
    void *buf = NULL;
    size_t bufsize = 0, i;
    WCHAR *tmp;
    HRESULT hr = S_OK;

    if (!add->n) return S_OK;
    if (is_file(zippath))
    {
        if (!zip_open_read(zippath, &in))
        {
            /* not a valid zip (e.g. 0 bytes) -> start a fresh archive */
            memset(&in, 0, sizeof(in));
        }
        else have_in = TRUE;
    }

    memset(&out, 0, sizeof(out));
    if (!mz_zip_writer_init_heap(&out, 0, 0)) { if (have_in) zip_close(&in); return E_OUTOFMEMORY; }

    if (have_in)
    {
        mz_uint n = mz_zip_reader_get_num_files(&in.zip);
        for (i = 0; i < n; i++)
        {
            WCHAR *nm = zip_entry_name(&in.zip, (mz_uint)i);
            WCHAR *cmp = nm;
            size_t ln;
            if (!nm) continue;
            ln = wcslen(cmp);
            if (ln && cmp[ln - 1] == '/') cmp[ln - 1] = 0; /* directory entry */
            if (!name_in_list(add, cmp)) mz_zip_writer_add_from_zip_reader(&out, &in.zip, (mz_uint)i);
            xfree(nm);
        }
    }

    for (i = 0; i < add->n && SUCCEEDED(hr); i++)
    {
        char *uname;
        if (add->v[i].dir)
        {
            size_t ln = wcslen(add->v[i].name);
            WCHAR *dn = xalloc((ln + 2) * sizeof(WCHAR));
            if (!dn) { hr = E_OUTOFMEMORY; break; }
            swprintf(dn, ln + 2, L"%ls/", add->v[i].name);
            uname = w2u(dn);
            xfree(dn);
            if (!uname || !mz_zip_writer_add_mem(&out, uname, NULL, 0, 0)) hr = E_FAIL;
            xfree(uname);
        }
        else
        {
            void *data;
            size_t size;
            FILETIME ft;
            time_t mt;
            if (!read_whole_file(add->v[i].src, &data, &size, &ft)) { hr = HRESULT_FROM_WIN32(GetLastError()); break; }
            mt = filetime_to_time_t(&ft);
            uname = w2u(add->v[i].name);
            if (!uname || !mz_zip_writer_add_mem_ex_v2(&out, uname, data, size, NULL, 0,
                                                     MZ_DEFAULT_LEVEL, 0, 0, &mt, NULL, 0, NULL, 0))
                hr = E_FAIL;
            xfree(uname);
            xfree(data);
        }
    }

    if (SUCCEEDED(hr) && !mz_zip_writer_finalize_heap_archive(&out, &buf, &bufsize)) hr = E_FAIL;
    if (have_in) zip_close(&in);

    if (SUCCEEDED(hr))
    {
        /* write to a temp file next to the zip, then replace atomically */
        size_t ln = wcslen(zippath) + 16;
        tmp = xalloc(ln * sizeof(WCHAR));
        if (!tmp) hr = E_OUTOFMEMORY;
        else
        {
            swprintf(tmp, ln, L"%ls.shimtmp", zippath);
            if (!write_whole_file(tmp, buf, bufsize, NULL)) hr = HRESULT_FROM_WIN32(GetLastError());
            else if (!MoveFileExW(tmp, zippath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            {
                hr = HRESULT_FROM_WIN32(GetLastError());
                DeleteFileW(tmp);
            }
            xfree(tmp);
        }
    }
    if (buf) mz_free(buf); /* finalize_heap hands ownership to us */
    mz_zip_writer_end(&out);
    return hr;
}

/* Extract entry 'inner' (file, or folder prefix; '' = everything) of zippath into destdir. */
static HRESULT zip_extract(const WCHAR *zippath, const WCHAR *inner, const WCHAR *destdir)
{
    zipfile_t z;
    mz_uint i, n;
    size_t li = wcslen(inner);
    /* strip parent folders of 'inner' from output names: a/b/c.txt extracted as c.txt */
    const WCHAR *slash = wcsrchr(inner, '/');
    size_t strip = slash ? (size_t)(slash - inner) + 1 : 0;
    HRESULT hr = S_OK;
    BOOL found = FALSE;

    if (!zip_open_read(zippath, &z)) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    n = mz_zip_reader_get_num_files(&z.zip);
    for (i = 0; i < n && SUCCEEDED(hr); i++)
    {
        mz_zip_archive_file_stat st;
        WCHAR *nm = zip_entry_name(&z.zip, i), *rel, *out, *p;
        BOOL isdir;
        if (!nm) continue;
        if (li && !(!_wcsicmp(nm, inner) ||
                    (!_wcsnicmp(nm, inner, li) && nm[li] == '/')))
        { xfree(nm); continue; }
        found = TRUE;
        mz_zip_reader_file_stat(&z.zip, i, &st);
        isdir = mz_zip_reader_is_file_a_directory(&z.zip, i);
        rel = nm + (li ? strip : 0);
        for (p = rel; *p; p++) if (*p == '/') *p = '\\';
        if (wcsstr(rel, L"..")) { xfree(nm); continue; } /* no path traversal */
        out = path_join(destdir, rel);
        if (!out) { xfree(nm); hr = E_OUTOFMEMORY; break; }
        if (isdir) mkdirs(out);
        else
        {
            size_t size;
            void *data;
            WCHAR *parent = wdup(out);
            FILETIME ft;
            if (parent) { ((WCHAR *)base_name(parent))[0] = 0; mkdirs(parent); xfree(parent); }
            data = mz_zip_reader_extract_to_heap(&z.zip, i, &size, 0);
            if (!data) hr = E_FAIL;
            else
            {
                time_t_to_filetime(st.m_time, &ft);
                if (!write_whole_file(out, data, size, &ft)) hr = HRESULT_FROM_WIN32(GetLastError());
                mz_free(data);
            }
        }
        xfree(out);
        xfree(nm);
    }
    zip_close(&z);
    if (SUCCEEDED(hr) && !found) hr = HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    return hr;
}

/* ------------------------------------------------------------------------- */
/* generic IDispatch object with a static member table                       */
/* ------------------------------------------------------------------------- */

typedef struct dispobj dispobj;
typedef HRESULT (*member_fn)(dispobj *This, DISPPARAMS *dp, VARIANT *res);
typedef struct { const WCHAR *name; DISPID id; member_fn fn; } member_t;

#define DISPID_SHIM_BASE 0x7F5A0000

struct dispobj
{
    IDispatch IDispatch_iface;
    LONG ref;
    const member_t *members;
    IDispatch *inner;             /* forward unknown members here (may be NULL) */
    void (*destroy)(dispobj *);
    /* payload */
    WCHAR *zippath;               /* zip folder / item / items: the archive */
    WCHAR *inner_path;            /* item: path inside archive ('/' separated) */
    BOOL isfolder;
    ULONGLONG size;
    time_t mtime;
    WCHAR **names;                /* items: list of top-level names */
    BOOL *dirs;
    ULONGLONG *sizes;
    time_t *mtimes;
    LONG count;
};

static inline dispobj *impl_from_IDispatch(IDispatch *iface)
{
    return CONTAINING_RECORD(iface, dispobj, IDispatch_iface);
}

static HRESULT WINAPI disp_QueryInterface(IDispatch *iface, REFIID riid, void **ppv)
{
    dispobj *This = impl_from_IDispatch(iface);
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDispatch) ||
        (IsEqualIID(riid, &IID_ZipShimItem) && This->inner_path))
    {
        *ppv = &This->IDispatch_iface;
        IDispatch_AddRef(iface);
        return S_OK;
    }
    /* expose the wrapped object's other interfaces (IShellDispatch*, Folder* ...) */
    if (This->inner) return IDispatch_QueryInterface(This->inner, riid, ppv);
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI disp_AddRef(IDispatch *iface)
{
    return InterlockedIncrement(&impl_from_IDispatch(iface)->ref);
}

static ULONG WINAPI disp_Release(IDispatch *iface)
{
    dispobj *This = impl_from_IDispatch(iface);
    LONG r = InterlockedDecrement(&This->ref);
    if (!r)
    {
        LONG i;
        if (This->destroy) This->destroy(This);
        if (This->inner) IDispatch_Release(This->inner);
        xfree(This->zippath);
        xfree(This->inner_path);
        for (i = 0; i < This->count; i++) if (This->names) xfree(This->names[i]);
        xfree(This->names);
        xfree(This->dirs);
        xfree(This->sizes);
        xfree(This->mtimes);
        xfree(This);
        InterlockedDecrement(&g_objects);
    }
    return r;
}

static HRESULT WINAPI disp_GetTypeInfoCount(IDispatch *iface, UINT *pctinfo)
{
    dispobj *This = impl_from_IDispatch(iface);
    if (This->inner) return IDispatch_GetTypeInfoCount(This->inner, pctinfo);
    *pctinfo = 0;
    return S_OK;
}

static HRESULT WINAPI disp_GetTypeInfo(IDispatch *iface, UINT i, LCID lcid, ITypeInfo **ti)
{
    dispobj *This = impl_from_IDispatch(iface);
    if (This->inner) return IDispatch_GetTypeInfo(This->inner, i, lcid, ti);
    *ti = NULL;
    return E_NOTIMPL;
}

static HRESULT WINAPI disp_GetIDsOfNames(IDispatch *iface, REFIID riid, LPOLESTR *names, UINT n,
                                         LCID lcid, DISPID *ids)
{
    dispobj *This = impl_from_IDispatch(iface);
    const member_t *m;
    UINT i;
    if (!n) return S_OK;
    for (m = This->members; m && m->name; m++)
    {
        if (!_wcsicmp(m->name, names[0]))
        {
            ids[0] = m->id;
            for (i = 1; i < n; i++) ids[i] = DISPID_UNKNOWN;
            return n > 1 ? DISP_E_UNKNOWNNAME : S_OK;
        }
    }
    if (This->inner) return IDispatch_GetIDsOfNames(This->inner, riid, names, n, lcid, ids);
    for (i = 0; i < n; i++) ids[i] = DISPID_UNKNOWN;
    return DISP_E_UNKNOWNNAME;
}

static HRESULT WINAPI disp_Invoke(IDispatch *iface, DISPID id, REFIID riid, LCID lcid, WORD flags,
                                  DISPPARAMS *dp, VARIANT *res, EXCEPINFO *ei, UINT *argerr)
{
    dispobj *This = impl_from_IDispatch(iface);
    const member_t *m;
    VARIANT tmp;
    HRESULT hr;
    DISPPARAMS empty = { NULL, NULL, 0, 0 };

    for (m = This->members; m && m->name; m++)
    {
        if (m->id == id)
        {
            if (!(flags & (DISPATCH_METHOD | DISPATCH_PROPERTYGET))) return DISP_E_MEMBERNOTFOUND;
            VariantInit(&tmp);
            hr = m->fn(This, dp ? dp : &empty, res ? res : &tmp);
            if (!res) VariantClear(&tmp);
            if (FAILED(hr) && ei && hr != DISP_E_BADPARAMCOUNT && hr != DISP_E_TYPEMISMATCH)
            {
                memset(ei, 0, sizeof(*ei));
                ei->scode = hr;
                ei->bstrSource = SysAllocString(L"qbuszipshim");
                ei->bstrDescription = SysAllocString(L"Compressed folder operation failed");
                return DISP_E_EXCEPTION;
            }
            return hr;
        }
    }
    if (This->inner) return IDispatch_Invoke(This->inner, id, riid, lcid, flags, dp, res, ei, argerr);
    return DISP_E_MEMBERNOTFOUND;
}

static IDispatchVtbl disp_vtbl =
{
    disp_QueryInterface, disp_AddRef, disp_Release,
    disp_GetTypeInfoCount, disp_GetTypeInfo, disp_GetIDsOfNames, disp_Invoke
};

static dispobj *dispobj_new(const member_t *members, IDispatch *inner)
{
    dispobj *o = xalloc(sizeof(*o));
    if (!o) return NULL;
    o->IDispatch_iface.lpVtbl = &disp_vtbl;
    o->ref = 1;
    o->members = members;
    o->inner = inner;
    if (inner) IDispatch_AddRef(inner);
    InterlockedIncrement(&g_objects);
    return o;
}

/* positional argument i (0 = first) of a DISPPARAMS, NULL if absent */
static VARIANT *arg(DISPPARAMS *dp, UINT i)
{
    UINT pos = dp->cArgs - dp->cNamedArgs;
    if (i >= pos) return NULL;
    return &dp->rgvarg[dp->cArgs - 1 - i];
}

static HRESULT ret_disp(VARIANT *res, dispobj *o)
{
    if (!o) return E_OUTOFMEMORY;
    V_VT(res) = VT_DISPATCH;
    V_DISPATCH(res) = &o->IDispatch_iface;
    return S_OK;
}

static HRESULT ret_str(VARIANT *res, const WCHAR *s)
{
    V_VT(res) = VT_BSTR;
    V_BSTR(res) = SysAllocString(s ? s : L"");
    return V_BSTR(res) ? S_OK : E_OUTOFMEMORY;
}

/* ------------------------------------------------------------------------- */
/* zip FolderItem                                                            */
/* ------------------------------------------------------------------------- */

static const member_t zipitem_members[];
static dispobj *zipfolder_new(const WCHAR *zippath);

static dispobj *zipitem_new(const WCHAR *zippath, const WCHAR *inner, BOOL isfolder, ULONGLONG size, time_t mt)
{
    dispobj *o = dispobj_new(zipitem_members, NULL);
    if (!o) return NULL;
    o->zippath = wdup(zippath);
    o->inner_path = wdup(inner);
    o->isfolder = isfolder;
    o->size = size;
    o->mtime = mt;
    return o;
}

static HRESULT zipitem_Name(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    const WCHAR *s = This->inner_path, *p;
    for (p = s; *p; p++) if (*p == '/') s = p + 1;
    return ret_str(res, s);
}

static HRESULT zipitem_Path(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    WCHAR *rel = wdup(This->inner_path), *p, *full;
    HRESULT hr;
    if (!rel) return E_OUTOFMEMORY;
    for (p = rel; *p; p++) if (*p == '/') *p = '\\';
    full = path_join(This->zippath, rel);
    hr = ret_str(res, full);
    xfree(full);
    xfree(rel);
    return hr;
}

static HRESULT zipitem_Size(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    V_VT(res) = VT_I4;
    V_I4(res) = (LONG)min(This->size, (ULONGLONG)0x7fffffff);
    return S_OK;
}

static HRESULT zipitem_IsFolder(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    V_VT(res) = VT_BOOL;
    V_BOOL(res) = This->isfolder ? VARIANT_TRUE : VARIANT_FALSE;
    return S_OK;
}

static HRESULT zipitem_False(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    V_VT(res) = VT_BOOL;
    V_BOOL(res) = VARIANT_FALSE;
    return S_OK;
}

static HRESULT zipitem_Type(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    return ret_str(res, This->isfolder ? L"File folder" : L"File");
}

static HRESULT zipitem_ModifyDate(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    FILETIME ft, lft;
    SYSTEMTIME st;
    time_t_to_filetime(This->mtime, &ft);
    FileTimeToLocalFileTime(&ft, &lft);
    FileTimeToSystemTime(&lft, &st);
    V_VT(res) = VT_DATE;
    SystemTimeToVariantTime(&st, &V_DATE(res));
    return S_OK;
}

static HRESULT zipitem_GetFolder(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    /* sub-folders inside a zip are not browsable by this shim */
    V_VT(res) = VT_DISPATCH;
    V_DISPATCH(res) = NULL;
    return S_OK;
}

static const member_t zipitem_members[] =
{
    { L"Name",       DISPID_VALUE,         zipitem_Name },
    { L"Path",       DISPID_SHIM_BASE + 1, zipitem_Path },
    { L"Size",       DISPID_SHIM_BASE + 2, zipitem_Size },
    { L"IsFolder",   DISPID_SHIM_BASE + 3, zipitem_IsFolder },
    { L"IsLink",     DISPID_SHIM_BASE + 4, zipitem_False },
    { L"IsFileSystem", DISPID_SHIM_BASE + 5, zipitem_False },
    { L"IsBrowsable", DISPID_SHIM_BASE + 6, zipitem_False },
    { L"Type",       DISPID_SHIM_BASE + 7, zipitem_Type },
    { L"ModifyDate", DISPID_SHIM_BASE + 8, zipitem_ModifyDate },
    { L"GetFolder",  DISPID_SHIM_BASE + 9, zipitem_GetFolder },
    { NULL }
};

/* ------------------------------------------------------------------------- */
/* zip FolderItems (+ IEnumVARIANT for For Each)                             */
/* ------------------------------------------------------------------------- */

typedef struct
{
    IEnumVARIANT IEnumVARIANT_iface;
    LONG ref;
    dispobj *items;
    LONG pos;
} enumvar;

static inline enumvar *impl_from_IEnumVARIANT(IEnumVARIANT *iface)
{
    return CONTAINING_RECORD(iface, enumvar, IEnumVARIANT_iface);
}

static HRESULT WINAPI ev_QueryInterface(IEnumVARIANT *iface, REFIID riid, void **ppv)
{
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IEnumVARIANT))
    {
        *ppv = iface;
        IEnumVARIANT_AddRef(iface);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI ev_AddRef(IEnumVARIANT *iface)
{
    return InterlockedIncrement(&impl_from_IEnumVARIANT(iface)->ref);
}

static ULONG WINAPI ev_Release(IEnumVARIANT *iface)
{
    enumvar *This = impl_from_IEnumVARIANT(iface);
    LONG r = InterlockedDecrement(&This->ref);
    if (!r)
    {
        IDispatch_Release(&This->items->IDispatch_iface);
        xfree(This);
        InterlockedDecrement(&g_objects);
    }
    return r;
}

static HRESULT WINAPI ev_Next(IEnumVARIANT *iface, ULONG celt, VARIANT *out, ULONG *fetched)
{
    enumvar *This = impl_from_IEnumVARIANT(iface);
    dispobj *it = This->items;
    ULONG got = 0;
    while (got < celt && This->pos < it->count)
    {
        LONG i = This->pos++;
        dispobj *item = zipitem_new(it->zippath, it->names[i], it->dirs[i], it->sizes[i], it->mtimes[i]);
        if (!item) break;
        V_VT(&out[got]) = VT_DISPATCH;
        V_DISPATCH(&out[got]) = &item->IDispatch_iface;
        got++;
    }
    if (fetched) *fetched = got;
    return got == celt ? S_OK : S_FALSE;
}

static HRESULT WINAPI ev_Skip(IEnumVARIANT *iface, ULONG celt)
{
    enumvar *This = impl_from_IEnumVARIANT(iface);
    This->pos += celt;
    if (This->pos > This->items->count) { This->pos = This->items->count; return S_FALSE; }
    return S_OK;
}

static HRESULT WINAPI ev_Reset(IEnumVARIANT *iface)
{
    impl_from_IEnumVARIANT(iface)->pos = 0;
    return S_OK;
}

static HRESULT enumvar_new(dispobj *items, LONG pos, IEnumVARIANT **out);

static HRESULT WINAPI ev_Clone(IEnumVARIANT *iface, IEnumVARIANT **out)
{
    enumvar *This = impl_from_IEnumVARIANT(iface);
    return enumvar_new(This->items, This->pos, out);
}

static IEnumVARIANTVtbl ev_vtbl =
{
    ev_QueryInterface, ev_AddRef, ev_Release, ev_Next, ev_Skip, ev_Reset, ev_Clone
};

static HRESULT enumvar_new(dispobj *items, LONG pos, IEnumVARIANT **out)
{
    enumvar *e = xalloc(sizeof(*e));
    if (!e) return E_OUTOFMEMORY;
    e->IEnumVARIANT_iface.lpVtbl = &ev_vtbl;
    e->ref = 1;
    e->items = items;
    e->pos = pos;
    IDispatch_AddRef(&items->IDispatch_iface);
    InterlockedIncrement(&g_objects);
    *out = &e->IEnumVARIANT_iface;
    return S_OK;
}

static HRESULT zipitems_Count(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    V_VT(res) = VT_I4;
    V_I4(res) = This->count;
    return S_OK;
}

static HRESULT zipitems_Item(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    VARIANT a, *p = arg(dp, 0);
    LONG i = -1;
    HRESULT hr;
    if (is_missing(p))
    {
        /* Items.Item() with no index: the folder itself - not supported, return Nothing */
        V_VT(res) = VT_DISPATCH;
        V_DISPATCH(res) = NULL;
        return S_OK;
    }
    if (FAILED(hr = arg_deref(p, &a))) return hr;
    if (V_VT(&a) == VT_BSTR)
    {
        LONG k;
        for (k = 0; k < This->count; k++) if (!_wcsicmp(This->names[k], V_BSTR(&a))) { i = k; break; }
    }
    else if (SUCCEEDED(VariantChangeType(&a, &a, 0, VT_I4))) i = V_I4(&a);
    VariantClear(&a);
    if (i < 0 || i >= This->count)
    {
        V_VT(res) = VT_DISPATCH;
        V_DISPATCH(res) = NULL;
        return S_OK;
    }
    return ret_disp(res, zipitem_new(This->zippath, This->names[i], This->dirs[i], This->sizes[i], This->mtimes[i]));
}

static HRESULT zipitems_NewEnum(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    IEnumVARIANT *e;
    HRESULT hr = enumvar_new(This, 0, &e);
    if (FAILED(hr)) return hr;
    V_VT(res) = VT_UNKNOWN;
    V_UNKNOWN(res) = (IUnknown *)e;
    return S_OK;
}

static const member_t zipitems_members[] =
{
    { L"Count",    DISPID_SHIM_BASE + 1, zipitems_Count },
    { L"Item",     DISPID_VALUE,         zipitems_Item },
    { L"_NewEnum", DISPID_NEWENUM,       zipitems_NewEnum },
    { NULL }
};

static dispobj *zipitems_new(const WCHAR *zippath)
{
    dispobj *o = dispobj_new(zipitems_members, NULL);
    zipfile_t z;
    mz_uint i, n;
    if (!o) return NULL;
    o->zippath = wdup(zippath);
    o->inner_path = wdup(L"");
    if (!zip_open_read(zippath, &z)) return o; /* empty / invalid zip: 0 items */
    n = mz_zip_reader_get_num_files(&z.zip);
    o->names = xalloc((n + 1) * sizeof(WCHAR *));
    o->dirs = xalloc((n + 1) * sizeof(BOOL));
    o->sizes = xalloc((n + 1) * sizeof(ULONGLONG));
    o->mtimes = xalloc((n + 1) * sizeof(time_t));
    if (!o->names || !o->dirs || !o->sizes || !o->mtimes) { zip_close(&z); return o; }
    for (i = 0; i < n; i++)
    {
        mz_zip_archive_file_stat st;
        WCHAR *nm = zip_entry_name(&z.zip, i), *slash;
        BOOL dir;
        LONG k;
        if (!nm) continue;
        mz_zip_reader_file_stat(&z.zip, i, &st);
        /* top-level name: first path component */
        slash = wcschr(nm, '/');
        dir = slash != NULL;
        if (slash) *slash = 0;
        if (!*nm) { xfree(nm); continue; }
        for (k = 0; k < o->count; k++) if (!_wcsicmp(o->names[k], nm)) break;
        if (k < o->count)
        {
            if (dir) o->dirs[k] = TRUE;
            xfree(nm);
            continue;
        }
        o->names[o->count] = nm;
        o->dirs[o->count] = dir;
        o->sizes[o->count] = dir ? 0 : st.m_uncomp_size;
        o->mtimes[o->count] = st.m_time;
        o->count++;
    }
    zip_close(&z);
    return o;
}

/* ------------------------------------------------------------------------- */
/* CopyHere: shared implementation                                           */
/* ------------------------------------------------------------------------- */

/* Resolve a CopyHere/MoveHere item argument. Exactly one of *zipitem / *path is set. */
static HRESULT resolve_item(VARIANT *v, dispobj **zipitem, WCHAR **path, IDispatch **items_disp)
{
    VARIANT a;
    HRESULT hr;
    *zipitem = NULL;
    *path = NULL;
    *items_disp = NULL;
    if (is_missing(v)) return DISP_E_PARAMNOTFOUND;
    if (FAILED(hr = arg_deref(v, &a))) return hr;
    if (V_VT(&a) == VT_BSTR)
    {
        *path = wdup(V_BSTR(&a));
    }
    else if ((V_VT(&a) == VT_DISPATCH || V_VT(&a) == VT_UNKNOWN) && V_UNKNOWN(&a))
    {
        IDispatch *d = NULL;
        void *mine = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface(V_UNKNOWN(&a), &IID_ZipShimItem, &mine)) && mine)
        {
            dispobj *o = impl_from_IDispatch((IDispatch *)mine);
            if (o->members == zipitems_members) *items_disp = (IDispatch *)mine; /* keep ref */
            else *zipitem = o;                                                  /* keep ref */
        }
        else if (SUCCEEDED(IUnknown_QueryInterface(V_UNKNOWN(&a), &IID_IDispatch, (void **)&d)))
        {
            BSTR p = disp_get_string(d, L"Path");
            if (p) { *path = wdup(p); SysFreeString(p); }
            else
            {
                /* maybe a real FolderItems collection: let the caller iterate */
                *items_disp = d;
                d = NULL;
            }
            if (d) IDispatch_Release(d);
        }
    }
    else if (SUCCEEDED(VariantChangeType(&a, &a, 0, VT_BSTR)))
    {
        *path = wdup(V_BSTR(&a));
    }
    VariantClear(&a);
    if (!*zipitem && !*path && !*items_disp) return DISP_E_TYPEMISMATCH;
    return S_OK;
}

static HRESULT copy_into_dir(const WCHAR *destdir, const WCHAR *src, LONG options, BOOL move)
{
    SHFILEOPSTRUCTW op;
    size_t ls = wcslen(src), ld = wcslen(destdir);
    WCHAR *from = xalloc((ls + 2) * sizeof(WCHAR)), *to = xalloc((ld + 2) * sizeof(WCHAR));
    int r;
    if (!from || !to) { xfree(from); xfree(to); return E_OUTOFMEMORY; }
    memcpy(from, src, ls * sizeof(WCHAR));
    memcpy(to, destdir, ld * sizeof(WCHAR));
    memset(&op, 0, sizeof(op));
    op.wFunc = move ? FO_MOVE : FO_COPY;
    op.pFrom = from;
    op.pTo = to;
    /* Folder.CopyHere's vOptions are FOF_* flags; never let a dialog block us forever */
    op.fFlags = (FILEOP_FLAGS)((options & 0xffff) | FOF_NOCONFIRMMKDIR);
    r = SHFileOperationW(&op);
    xfree(from);
    xfree(to);
    if (r) return HRESULT_FROM_WIN32(r > 0 && r < 0x70 ? (DWORD)r : ERROR_GEN_FAILURE);
    return op.fAnyOperationsAborted ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : S_OK;
}

/* destination is a zip file */
static HRESULT copyhere_to_zip(const WCHAR *zippath, VARIANT *item)
{
    dispobj *zi;
    WCHAR *path;
    IDispatch *items;
    HRESULT hr = resolve_item(item, &zi, &path, &items);
    addlist_t l = { 0 };
    if (FAILED(hr)) return hr;
    if (zi)
    {
        /* zip -> zip: extract to a temp dir, then add */
        WCHAR tmpdir[MAX_PATH + 1], sub[MAX_PATH + 32];
        GetTempPathW(MAX_PATH, tmpdir);
        swprintf(sub, MAX_PATH + 32, L"%lsqbzs%08lx", tmpdir, GetTickCount());
        mkdirs(sub);
        hr = zip_extract(zi->zippath, zi->inner_path, sub);
        if (SUCCEEDED(hr))
        {
            WCHAR *pat = path_join(sub, L"*");
            if (pat) collect_source(&l, pat);
            xfree(pat);
            hr = zip_add(zippath, &l);
        }
        IDispatch_Release(&zi->IDispatch_iface);
        addlist_free(&l);
        {
            SHFILEOPSTRUCTW op;
            size_t ln = wcslen(sub);
            WCHAR *dz = xalloc((ln + 2) * sizeof(WCHAR));
            if (dz)
            {
                memcpy(dz, sub, ln * sizeof(WCHAR));
                memset(&op, 0, sizeof(op));
                op.wFunc = FO_DELETE;
                op.pFrom = dz;
                op.fFlags = FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
                SHFileOperationW(&op);
                xfree(dz);
            }
        }
        return hr;
    }
    if (items)
    {
        /* FolderItems collection: add each item's Path */
        DISPPARAMS dp = { NULL, NULL, 0, 0 };
        VARIANT r;
        VariantInit(&r);
        if (SUCCEEDED(IDispatch_Invoke(items, DISPID_NEWENUM, &IID_NULL, LOCALE_USER_DEFAULT,
                                       DISPATCH_METHOD | DISPATCH_PROPERTYGET, &dp, &r, NULL, NULL)) &&
            (V_VT(&r) == VT_UNKNOWN || V_VT(&r) == VT_DISPATCH) && V_UNKNOWN(&r))
        {
            IEnumVARIANT *e;
            if (SUCCEEDED(IUnknown_QueryInterface(V_UNKNOWN(&r), &IID_IEnumVARIANT, (void **)&e)))
            {
                VARIANT v;
                ULONG got;
                VariantInit(&v);
                while (IEnumVARIANT_Next(e, 1, &v, &got) == S_OK && got)
                {
                    if (V_VT(&v) == VT_DISPATCH && V_DISPATCH(&v))
                    {
                        BSTR p = disp_get_string(V_DISPATCH(&v), L"Path");
                        if (p) { collect_source(&l, p); SysFreeString(p); }
                    }
                    VariantClear(&v);
                }
                IEnumVARIANT_Release(e);
            }
        }
        VariantClear(&r);
        IDispatch_Release(items);
        hr = l.n ? zip_add(zippath, &l) : HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        addlist_free(&l);
        return hr;
    }
    collect_source(&l, path);
    hr = l.n ? zip_add(zippath, &l) : HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    addlist_free(&l);
    xfree(path);
    return hr;
}

/* destination is a normal directory */
static HRESULT copyhere_to_dir(const WCHAR *destdir, VARIANT *item, VARIANT *options, BOOL move)
{
    dispobj *zi;
    WCHAR *path;
    IDispatch *items;
    LONG opt = 0;
    HRESULT hr;

    if (!is_missing(options))
    {
        VARIANT o;
        if (SUCCEEDED(arg_deref(options, &o)) && SUCCEEDED(VariantChangeType(&o, &o, 0, VT_I4))) opt = V_I4(&o);
        VariantClear(&o);
    }
    hr = resolve_item(item, &zi, &path, &items);
    if (FAILED(hr)) return hr;

    if (zi)
    {
        hr = zip_extract(zi->zippath, zi->inner_path, destdir);
        IDispatch_Release(&zi->IDispatch_iface);
        return hr;
    }
    if (items)
    {
        /* our zip FolderItems collection or a real one */
        dispobj *mine = NULL;
        void *p = NULL;
        if (SUCCEEDED(IDispatch_QueryInterface(items, &IID_ZipShimItem, &p)) && p)
        {
            mine = impl_from_IDispatch((IDispatch *)p);
            hr = zip_extract(mine->zippath, L"", destdir);
            IDispatch_Release((IDispatch *)p);
        }
        else
        {
            DISPPARAMS dp = { NULL, NULL, 0, 0 };
            VARIANT r;
            VariantInit(&r);
            hr = IDispatch_Invoke(items, DISPID_NEWENUM, &IID_NULL, LOCALE_USER_DEFAULT,
                                  DISPATCH_METHOD | DISPATCH_PROPERTYGET, &dp, &r, NULL, NULL);
            if (SUCCEEDED(hr) && (V_VT(&r) == VT_UNKNOWN || V_VT(&r) == VT_DISPATCH) && V_UNKNOWN(&r))
            {
                IEnumVARIANT *e;
                if (SUCCEEDED(hr = IUnknown_QueryInterface(V_UNKNOWN(&r), &IID_IEnumVARIANT, (void **)&e)))
                {
                    VARIANT v;
                    ULONG got;
                    VariantInit(&v);
                    while (SUCCEEDED(hr) && IEnumVARIANT_Next(e, 1, &v, &got) == S_OK && got)
                    {
                        hr = copyhere_to_dir(destdir, &v, options, move);
                        VariantClear(&v);
                    }
                    IEnumVARIANT_Release(e);
                }
            }
            VariantClear(&r);
        }
        IDispatch_Release(items);
        return hr;
    }

    /* plain path: may itself point into a zip, e.g. C:\a\b.zip\file.qdb */
    {
        WCHAR *z = path, *p;
        WCHAR *lower = wdup(path);
        WCHAR *hit = NULL;
        for (p = lower; p && *p; p++) *p = towlower(*p);
        if (lower)
        {
            WCHAR *s = lower;
            while ((s = wcsstr(s, L".zip\\")))
            {
                size_t off = (size_t)(s - lower) + 4;
                WCHAR c = z[off];
                z[off] = 0;
                if (is_file(z)) { hit = z + off + 1; z[off] = c; break; }
                z[off] = c;
                s += 5;
            }
        }
        if (hit)
        {
            WCHAR *zp = wdup(path), *inner = wdup(hit);
            zp[hit - path - 1] = 0;
            for (p = inner; *p; p++) if (*p == '\\') *p = '/';
            hr = zip_extract(zp, inner, destdir);
            xfree(zp);
            xfree(inner);
        }
        else
            hr = copy_into_dir(destdir, path, opt, move);
        xfree(lower);
    }
    xfree(path);
    return hr;
}

/* ------------------------------------------------------------------------- */
/* zip Folder                                                                */
/* ------------------------------------------------------------------------- */

static HRESULT zipfolder_CopyHere(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    VARIANT *item = arg(dp, 0);
    if (!item) return DISP_E_BADPARAMCOUNT;
    V_VT(res) = VT_EMPTY;
    return copyhere_to_zip(This->zippath, item);
}

static HRESULT zipfolder_Items(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    return ret_disp(res, zipitems_new(This->zippath));
}

static HRESULT zipfolder_Title(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    return ret_str(res, base_name(This->zippath));
}

static HRESULT zipfolder_ParseName(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    VARIANT a, *p = arg(dp, 0);
    dispobj *items;
    LONG k;
    HRESULT hr;
    if (!p) return DISP_E_BADPARAMCOUNT;
    if (FAILED(hr = arg_deref(p, &a))) return hr;
    if (V_VT(&a) != VT_BSTR && FAILED(VariantChangeType(&a, &a, 0, VT_BSTR))) { VariantClear(&a); return DISP_E_TYPEMISMATCH; }
    items = zipitems_new(This->zippath);
    V_VT(res) = VT_DISPATCH;
    V_DISPATCH(res) = NULL;
    if (items)
    {
        for (k = 0; k < items->count; k++)
            if (!_wcsicmp(items->names[k], V_BSTR(&a)))
            {
                ret_disp(res, zipitem_new(This->zippath, items->names[k], items->dirs[k], items->sizes[k], items->mtimes[k]));
                break;
            }
        IDispatch_Release(&items->IDispatch_iface);
    }
    VariantClear(&a);
    return S_OK;
}

static HRESULT zipfolder_Self(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    /* a FolderItem for the zip file itself: report it as a plain path item */
    return ret_disp(res, zipitem_new(This->zippath, L"", TRUE, 0, 0));
}

static HRESULT zipfolder_ParentFolder(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    V_VT(res) = VT_DISPATCH;
    V_DISPATCH(res) = NULL;
    return S_OK;
}

static const member_t zipfolder_members[] =
{
    { L"CopyHere",     DISPID_SHIM_BASE + 1, zipfolder_CopyHere },
    { L"MoveHere",     DISPID_SHIM_BASE + 2, zipfolder_CopyHere },
    { L"Items",        DISPID_SHIM_BASE + 3, zipfolder_Items },
    { L"Title",        DISPID_VALUE,         zipfolder_Title },
    { L"ParseName",    DISPID_SHIM_BASE + 4, zipfolder_ParseName },
    { L"Self",         DISPID_SHIM_BASE + 5, zipfolder_Self },
    { L"ParentFolder", DISPID_SHIM_BASE + 6, zipfolder_ParentFolder },
    { NULL }
};

static dispobj *zipfolder_new(const WCHAR *zippath)
{
    dispobj *o = dispobj_new(zipfolder_members, NULL);
    if (o) o->zippath = wdup(zippath);
    return o;
}

/* ------------------------------------------------------------------------- */
/* wrapped real Folder: forward everything, implement CopyHere / MoveHere    */
/* ------------------------------------------------------------------------- */

static HRESULT realfolder_dir(dispobj *This, WCHAR **dir)
{
    /* Folder.Self.Path */
    DISPID id;
    LPOLESTR n = (LPOLESTR)L"Self";
    DISPPARAMS dp = { NULL, NULL, 0, 0 };
    VARIANT r;
    BSTR p;
    *dir = NULL;
    if (FAILED(IDispatch_GetIDsOfNames(This->inner, &IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id))) return E_FAIL;
    VariantInit(&r);
    if (FAILED(IDispatch_Invoke(This->inner, id, &IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYGET, &dp, &r, NULL, NULL)))
        return E_FAIL;
    if (V_VT(&r) != VT_DISPATCH || !V_DISPATCH(&r)) { VariantClear(&r); return E_FAIL; }
    p = disp_get_string(V_DISPATCH(&r), L"Path");
    VariantClear(&r);
    if (!p) return E_FAIL;
    *dir = wdup(p);
    SysFreeString(p);
    return *dir ? S_OK : E_OUTOFMEMORY;
}

static HRESULT realfolder_copymove(dispobj *This, DISPPARAMS *dp, VARIANT *res, BOOL move)
{
    WCHAR *dir;
    HRESULT hr;
    VARIANT *item = arg(dp, 0);
    if (!item) return DISP_E_BADPARAMCOUNT;
    if (FAILED(hr = realfolder_dir(This, &dir))) return hr;
    V_VT(res) = VT_EMPTY;
    hr = copyhere_to_dir(dir, item, arg(dp, 1), move);
    xfree(dir);
    return hr;
}

static HRESULT realfolder_CopyHere(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    return realfolder_copymove(This, dp, res, FALSE);
}

static HRESULT realfolder_MoveHere(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    return realfolder_copymove(This, dp, res, TRUE);
}

static const member_t realfolder_members[] =
{
    { L"CopyHere", DISPID_SHIM_BASE + 1, realfolder_CopyHere },
    { L"MoveHere", DISPID_SHIM_BASE + 2, realfolder_MoveHere },
    { NULL }
};

/* ------------------------------------------------------------------------- */
/* Shell.Application proxy                                                   */
/* ------------------------------------------------------------------------- */

static HRESULT shell_NameSpace(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    VARIANT a, *p = arg(dp, 0);
    HRESULT hr;
    DISPID id;
    LPOLESTR n = (LPOLESTR)L"NameSpace";

    if (!p) return DISP_E_BADPARAMCOUNT;
    if (FAILED(hr = arg_deref(p, &a))) return hr;
    if (V_VT(&a) == VT_BSTR && V_BSTR(&a))
    {
        WCHAR *path = wdup(V_BSTR(&a));
        if (path)
        {
            strip_trailing_slashes(path);
            if (ends_with_ci(path, L".zip") && is_file(path))
            {
                VariantClear(&a);
                hr = ret_disp(res, zipfolder_new(path));
                xfree(path);
                return hr;
            }
            xfree(path);
        }
    }

    /* everything else: Wine's implementation, with the Folder wrapped */
    if (SUCCEEDED(hr = IDispatch_GetIDsOfNames(This->inner, &IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id)))
    {
        DISPPARAMS d2 = { &a, NULL, 1, 0 };
        VARIANT r;
        VariantInit(&r);
        hr = IDispatch_Invoke(This->inner, id, &IID_NULL, LOCALE_USER_DEFAULT,
                              DISPATCH_METHOD | DISPATCH_PROPERTYGET, &d2, &r, NULL, NULL);
        if (SUCCEEDED(hr) && V_VT(&r) == VT_DISPATCH && V_DISPATCH(&r))
        {
            dispobj *w = dispobj_new(realfolder_members, V_DISPATCH(&r));
            VariantClear(&r);
            hr = ret_disp(res, w);
        }
        else if (SUCCEEDED(hr)) *res = r;
    }
    VariantClear(&a);
    return hr;
}

static const member_t shell_members[] =
{
    { L"NameSpace", DISPID_SHIM_BASE + 1, shell_NameSpace },
    { NULL }
};

/* ------------------------------------------------------------------------- */
/* MSXML2.ServerXMLHTTP proxy                                                */
/* ------------------------------------------------------------------------- */

/* The options only relax certificate checks, pick a client certificate or change URL
 * escaping. Ignoring them is safe: certificates are then simply always checked. */
static HRESULT http_setOption(dispobj *This, DISPPARAMS *dp, VARIANT *res)
{
    return arg(dp, 1) ? S_OK : DISP_E_BADPARAMCOUNT;
}

static const member_t http_members[] =
{
    { L"setOption", DISPID_SHIM_BASE + 1, http_setOption },
    { NULL }
};

/* ------------------------------------------------------------------------- */
/* class factory + DLL entry points                                          */
/* ------------------------------------------------------------------------- */

typedef struct
{
    IClassFactory IClassFactory_iface;
    const CLSID *clsid, *real;
    const WCHAR *clsid_str, *real_str, *desc;
    const WCHAR *progids[2];
    const member_t *members;
} shimclass_t;

static HRESULT WINAPI cf_QueryInterface(IClassFactory *iface, REFIID riid, void **ppv)
{
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IClassFactory))
    {
        *ppv = iface;
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI cf_AddRef(IClassFactory *iface) { return 2; }
static ULONG WINAPI cf_Release(IClassFactory *iface) { return 1; }

static HRESULT WINAPI cf_CreateInstance(IClassFactory *iface, IUnknown *outer, REFIID riid, void **ppv)
{
    const shimclass_t *cls = CONTAINING_RECORD(iface, shimclass_t, IClassFactory_iface);
    IDispatch *real = NULL;
    dispobj *o;
    HRESULT hr;
    *ppv = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    hr = CoCreateInstance(cls->real, NULL, CLSCTX_INPROC_SERVER, &IID_IDispatch, (void **)&real);
    if (FAILED(hr)) return hr;
    o = dispobj_new(cls->members, real);
    IDispatch_Release(real);
    if (!o) return E_OUTOFMEMORY;
    hr = IDispatch_QueryInterface(&o->IDispatch_iface, riid, ppv);
    IDispatch_Release(&o->IDispatch_iface);
    return hr;
}

static HRESULT WINAPI cf_LockServer(IClassFactory *iface, BOOL lock)
{
    if (lock) InterlockedIncrement(&g_locks);
    else InterlockedDecrement(&g_locks);
    return S_OK;
}

static IClassFactoryVtbl cf_vtbl =
{
    cf_QueryInterface, cf_AddRef, cf_Release, cf_CreateInstance, cf_LockServer
};
static shimclass_t g_classes[] =
{
    { { &cf_vtbl }, &CLSID_ZipShim, &CLSID_RealShell, CLSID_ZipShim_str, CLSID_RealShell_str,
      L"Shell.Application zip-folder shim (qbuszipshim)",
      { L"Shell.Application", L"Shell.Application.1" }, shell_members },
    { { &cf_vtbl }, &CLSID_HttpShim, &CLSID_RealHttp, CLSID_HttpShim_str, CLSID_RealHttp_str,
      L"MSXML2.ServerXMLHTTP setOption shim (qbuszipshim)",
      { L"MSXML2.ServerXMLHTTP", L"MSXML2.ServerXMLHTTP.3.0" }, http_members },
};

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_hinst = inst;
        DisableThreadLibraryCalls(inst);
    }
    return TRUE;
}

HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void **ppv)
{
    size_t c;
    for (c = 0; c < ARRAYSIZE(g_classes); c++)
        if (IsEqualCLSID(clsid, g_classes[c].clsid))
            return IClassFactory_QueryInterface(&g_classes[c].IClassFactory_iface, riid, ppv);
    *ppv = NULL;
    return CLASS_E_CLASSNOTAVAILABLE;
}

HRESULT WINAPI DllCanUnloadNow(void)
{
    return (g_objects == 0 && g_locks == 0) ? S_OK : S_FALSE;
}

static LONG set_str(HKEY root, const WCHAR *sub, const WCHAR *name, const WCHAR *val)
{
    HKEY k;
    LONG r = RegCreateKeyExW(root, sub, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL);
    if (r) return r;
    r = RegSetValueExW(k, name, 0, REG_SZ, (const BYTE *)val, (DWORD)((wcslen(val) + 1) * sizeof(WCHAR)));
    RegCloseKey(k);
    return r;
}

HRESULT WINAPI DllRegisterServer(void)
{
    WCHAR path[MAX_PATH], key[128];
    LONG r;
    size_t c, i;
    GetModuleFileNameW(g_hinst, path, MAX_PATH);
    for (c = 0; c < ARRAYSIZE(g_classes); c++)
    {
        const shimclass_t *cls = &g_classes[c];
        swprintf(key, 128, L"CLSID\\%ls", cls->clsid_str);
        if ((r = set_str(HKEY_CLASSES_ROOT, key, NULL, cls->desc))) return HRESULT_FROM_WIN32(r);
        swprintf(key, 128, L"CLSID\\%ls\\InprocServer32", cls->clsid_str);
        if ((r = set_str(HKEY_CLASSES_ROOT, key, NULL, path))) return HRESULT_FROM_WIN32(r);
        if ((r = set_str(HKEY_CLASSES_ROOT, key, L"ThreadingModel", L"Apartment"))) return HRESULT_FROM_WIN32(r);
        for (i = 0; i < ARRAYSIZE(cls->progids); i++)
        {
            swprintf(key, 128, L"%ls\\CLSID", cls->progids[i]);
            if ((r = set_str(HKEY_CLASSES_ROOT, key, NULL, cls->clsid_str))) return HRESULT_FROM_WIN32(r);
        }
    }
    return S_OK;
}

HRESULT WINAPI DllUnregisterServer(void)
{
    WCHAR key[128];
    size_t c, i;
    for (c = 0; c < ARRAYSIZE(g_classes); c++)
    {
        const shimclass_t *cls = &g_classes[c];
        for (i = 0; i < ARRAYSIZE(cls->progids); i++)
        {
            swprintf(key, 128, L"%ls\\CLSID", cls->progids[i]);
            set_str(HKEY_CLASSES_ROOT, key, NULL, cls->real_str);
        }
        swprintf(key, 128, L"CLSID\\%ls", cls->clsid_str);
        RegDeleteTreeW(HKEY_CLASSES_ROOT, key);
    }
    return S_OK;
}
