/*
 * The launcher's OS layer for Windows (MinGW-w64). Not compiled or tested
 * yet: see pc/windows/README.md.
 *
 * Paths are UTF-8 throughout: the executable carries a manifest with
 * <activeCodePage>UTF-8</activeCodePage> (pc/windows/launcher.manifest,
 * Windows 10 1903 and later), so the C library's fopen and the -A Win32
 * functions take UTF-8 file names.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "launcher.h"

const char *lp_home(void)
{
    static char home[LP_PATH];
    const char *h;

    if (home[0])
        return home;
    h = getenv("USERPROFILE");
    snprintf(home, sizeof(home), "%s", h && *h ? h : "C:\\");
    return home;
}

static void known(char *out, size_t size, int csidl, const char *sub)
{
    char base[MAX_PATH];

    if (SHGetFolderPathA(NULL, csidl | CSIDL_FLAG_CREATE, NULL, 0, base) != S_OK)
        snprintf(base, sizeof(base), "%s", lp_home());
    snprintf(out, size, "%s\\%s", base, sub);
}

/* Portable layout: when the launcher's folder is writable, everything lives
 * next to it (settings, saves, mods), like the AppImage's mods folder. */
static int portable(void)
{
    char d[LP_PATH];

    lp_exe_dir(d, sizeof(d));
    return lp_writable_dir(d);
}

void lp_config_dir(char *out, size_t size)
{
    if (portable()) {
        char d[LP_PATH];

        lp_exe_dir(d, sizeof(d));
        snprintf(out, size, "%s\\user", d);
    } else {
        known(out, size, CSIDL_APPDATA, "xenosaga-pc");
    }
}

void lp_data_dir(char *out, size_t size)
{
    if (portable()) {
        char d[LP_PATH];

        lp_exe_dir(d, sizeof(d));
        snprintf(out, size, "%s\\user", d);
    } else {
        known(out, size, CSIDL_LOCAL_APPDATA, "xenosaga-pc");
    }
}

void lp_exe_dir(char *out, size_t size)
{
    char buf[LP_PATH];
    DWORD n = GetModuleFileNameA(NULL, buf, sizeof(buf));
    char *s;

    if (n == 0 || n >= sizeof(buf)) {
        snprintf(out, size, ".");
        return;
    }
    s = strrchr(buf, '\\');
    if (s)
        *s = 0;
    snprintf(out, size, "%s", buf);
}

int lp_mkdirs(const char *path)
{
    char tmp[LP_PATH];
    size_t n;

    snprintf(tmp, sizeof(tmp), "%s", path);
    n = strlen(tmp);
    for (size_t i = 0; i < n; i++)
        if (tmp[i] == '/')
            tmp[i] = '\\';
    for (size_t i = 3; i <= n; i++) {      /* skip "C:\" */
        if (tmp[i] == '\\' || tmp[i] == 0) {
            char c = tmp[i];

            tmp[i] = 0;
            CreateDirectoryA(tmp, NULL);
            tmp[i] = c;
        }
    }
    return lp_isdir(path) ? 0 : -1;
}

int lp_isfile(const char *path)
{
    DWORD a = GetFileAttributesA(path);

    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

int lp_isdir(const char *path)
{
    DWORD a = GetFileAttributesA(path);

    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

long long lp_filesize(const char *path)
{
    WIN32_FILE_ATTRIBUTE_DATA d;

    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &d))
        return -1;
    return (long long)d.nFileSizeHigh << 32 | d.nFileSizeLow;
}

int lp_replace(const char *from, const char *to)
{
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0 : -1;
}

int lp_remove(const char *path) { return DeleteFileA(path) ? 0 : -1; }

int lp_cpus(void)
{
    SYSTEM_INFO si;

    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 1;
}

void lp_setenv(const char *name, const char *value)
{
    SetEnvironmentVariableA(name, value);   /* NULL removes; children inherit it */
    _putenv_s(name, value ? value : "");    /* and getenv() in this process sees it */
}

int lp_writable_dir(const char *path)
{
    char probe[LP_PATH];
    HANDLE h;

    snprintf(probe, sizeof(probe), "%s\\.write-test", path);
    h = CreateFileA(probe, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    CloseHandle(h);
    return 1;
}

/* ---- processes ---- */

struct LpProc {
    HANDLE proc, in, out;
    char buf[4096];
    int len;
};

/* One command line from argv, quoted the way CommandLineToArgvW reads it. */
static void quote_args(const char *const argv[], char *out, size_t size)
{
    size_t k = 0;

    for (int i = 0; argv[i] && k + 4 < size; i++) {
        const char *a = argv[i];
        int q = !*a || strpbrk(a, " \t\"") != NULL;

        if (i)
            out[k++] = ' ';
        if (q)
            out[k++] = '"';
        for (; *a && k + 4 < size; a++) {
            int bs = 0;

            while (*a == '\\') {
                bs++;
                a++;
            }
            if (*a == '"' || (!*a && q))
                bs *= 2;
            while (bs-- > 0 && k + 4 < size)
                out[k++] = '\\';
            if (!*a)
                break;
            if (*a == '"')
                out[k++] = '\\';
            out[k++] = *a;
        }
        if (q)
            out[k++] = '"';
    }
    out[k] = 0;
}

static CRITICAL_SECTION spawn_lock;

static void __attribute__((constructor)) spawn_lock_init(void) { InitializeCriticalSection(&spawn_lock); }

LpProc *lp_spawn(const char *const argv[], int pipe_in, int pipe_out, const char *err_log)
{
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    STARTUPINFOEXA si;
    PROCESS_INFORMATION pi;
    HANDLE inherit[3];
    int ninherit;
    SIZE_T attr_size = 0;
    static __thread unsigned char attr_buf[256];
    BOOL ok;
    HANDLE in_r = NULL, in_w = NULL, out_r = NULL, out_w = NULL, err = NULL, nul;
    static __thread char cmd[32768];
    LpProc *p = calloc(1, sizeof(*p));

    if (!p)
        return NULL;
    nul = CreateFileA("NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0,
                      NULL);
    if (pipe_in && CreatePipe(&in_r, &in_w, &sa, 1 << 16))
        SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    if (pipe_out && CreatePipe(&out_r, &out_w, &sa, 1 << 16))
        SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    if (err_log) {
        err = CreateFileA(err_log, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_ALWAYS, 0, NULL);
        if (err == INVALID_HANDLE_VALUE)
            err = NULL;
    }
    memset(&si, 0, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = pipe_in ? in_r : nul;
    si.StartupInfo.hStdOutput = pipe_out ? out_w : nul;
    si.StartupInfo.hStdError = err ? err : nul;
    /* The child inherits only its three handles: otherwise every inheritable
     * handle of the launcher (other workers' files and pipes) goes along and
     * stays open in it, so those files cannot be deleted in time. */
    inherit[0] = si.StartupInfo.hStdInput;
    inherit[1] = si.StartupInfo.hStdOutput;
    inherit[2] = si.StartupInfo.hStdError;
    ninherit = inherit[2] == inherit[0] || inherit[2] == inherit[1] ? 2 : 3;
    if (inherit[1] == inherit[0])
        inherit[1] = inherit[2], ninherit--;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
    si.lpAttributeList = attr_size <= sizeof(attr_buf) ? (LPPROC_THREAD_ATTRIBUTE_LIST)attr_buf : NULL;
    if (si.lpAttributeList &&
        (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr_size) ||
         !UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                    (size_t)ninherit * sizeof(HANDLE), NULL, NULL)))
        si.lpAttributeList = NULL;
    quote_args(argv, cmd, sizeof(cmd));
    EnterCriticalSection(&spawn_lock);
    ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE,
                        CREATE_NO_WINDOW | (si.lpAttributeList ? EXTENDED_STARTUPINFO_PRESENT : 0), NULL, NULL,
                        &si.StartupInfo, &pi);
    LeaveCriticalSection(&spawn_lock);
    if (si.lpAttributeList)
        DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!ok) {
        if (in_r) CloseHandle(in_r);
        if (in_w) CloseHandle(in_w);
        if (out_r) CloseHandle(out_r);
        if (out_w) CloseHandle(out_w);
        if (err) CloseHandle(err);
        CloseHandle(nul);
        free(p);
        return NULL;
    }
    CloseHandle(pi.hThread);
    if (in_r) CloseHandle(in_r);
    if (out_w) CloseHandle(out_w);
    if (err) CloseHandle(err);
    CloseHandle(nul);
    p->proc = pi.hProcess;
    p->in = in_w;
    p->out = out_r;
    return p;
}

int lp_proc_write(LpProc *p, const void *data, size_t n)
{
    const char *d = data;

    while (n) {
        DWORD w = 0;

        if (!WriteFile(p->in, d, n > (1u << 20) ? (1u << 20) : (DWORD)n, &w, NULL) || w == 0)
            return 0;
        d += w;
        n -= w;
    }
    return 1;
}

void lp_proc_close_in(LpProc *p)
{
    if (p->in)
        CloseHandle(p->in);
    p->in = NULL;
}

int lp_proc_readline(LpProc *p, char *buf, size_t size)
{
    for (;;) {
        char *nl = memchr(p->buf, '\n', (size_t)p->len);

        if (nl || p->len == (int)sizeof(p->buf)) {
            size_t k = nl ? (size_t)(nl - p->buf) : (size_t)p->len;
            size_t c = k < size - 1 ? k : size - 1;

            memcpy(buf, p->buf, c);
            buf[c] = 0;
            if (c && buf[c - 1] == '\r')
                buf[c - 1] = 0;
            k += nl ? 1 : 0;
            memmove(p->buf, p->buf + k, (size_t)p->len - k);
            p->len -= (int)k;
            return 1;
        }
        if (!p->out)
            return 0;
        {
            DWORD r = 0;

            if (!ReadFile(p->out, p->buf + p->len, (DWORD)(sizeof(p->buf) - (size_t)p->len), &r, NULL) || r == 0) {
                CloseHandle(p->out);
                p->out = NULL;
                if (p->len) {
                    p->buf[p->len < (int)sizeof(p->buf) ? p->len : (int)sizeof(p->buf) - 1] = '\n';
                    p->len++;
                    continue;
                }
                return 0;
            }
            p->len += (int)r;
        }
    }
}

int lp_proc_wait(LpProc *p)
{
    DWORD code = 128;

    lp_proc_close_in(p);
    if (p->out)
        CloseHandle(p->out);
    WaitForSingleObject(p->proc, INFINITE);
    GetExitCodeProcess(p->proc, &code);
    CloseHandle(p->proc);
    free(p);
    return (int)code;
}

void lp_proc_kill(LpProc *p) { TerminateProcess(p->proc, 1); }

/* No exec on Windows: start the game, wait for it, pass its exit code on. */
int lp_exec(const char *const argv[])
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    static char cmd[32768];
    DWORD code = 1;

    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    quote_args(argv, cmd, sizeof(cmd));
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
        return -1;
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    exit((int)code);
}

/* ---- folders ---- */

static int cmp_ent(const void *a, const void *b)
{
    const LpDirEnt *x = a, *y = b;

    if (x->is_dir != y->is_dir)
        return y->is_dir - x->is_dir;
    return _stricmp(x->name, y->name);
}

int lp_list_dir(const char *dir, LpDirEnt **out)
{
    char pat[LP_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    LpDirEnt *v = NULL;
    int n = 0, cap = 0;

    *out = NULL;
    snprintf(pat, sizeof(pat), "%s%s*", dir, dir[0] && dir[strlen(dir) - 1] == '\\' ? "" : "\\");
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    do {
        if (fd.cFileName[0] == '.' || (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)))
            continue;
        if (n == cap) {
            LpDirEnt *nv = realloc(v, (size_t)(cap = cap ? cap * 2 : 64) * sizeof(*v));

            if (!nv)
                break;
            v = nv;
        }
        snprintf(v[n].name, sizeof(v[n].name), "%s", fd.cFileName);
        v[n].is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        n++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    qsort(v, (size_t)n, sizeof(*v), cmp_ent);
    *out = v;
    return n;
}

int lp_roots(LpDirEnt **out)
{
    DWORD drives = GetLogicalDrives();
    LpDirEnt *v = calloc(28, sizeof(*v));
    int k = 0;

    if (!v)
        return 0;
    snprintf(v[k].name, sizeof(v[k].name), "%s", lp_home());
    v[k++].is_dir = 1;
    for (int i = 0; i < 26; i++)
        if (drives & (1u << i)) {
            snprintf(v[k].name, sizeof(v[k].name), "%c:\\", 'A' + i);
            v[k++].is_dir = 1;
        }
    *out = v;
    return k;
}
