/* The launcher's OS layer for Linux (and other POSIX systems). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "launcher.h"

const char *lp_home(void)
{
    const char *h = getenv("HOME");
    struct passwd *pw;

    if (h && *h)
        return h;
    pw = getpwuid(getuid());
    return pw ? pw->pw_dir : "/";
}

static void xdg(char *out, size_t size, const char *var, const char *fallback)
{
    const char *x = getenv(var);

    if (x && *x)
        snprintf(out, size, "%s/xenosaga-pc", x);
    else
        snprintf(out, size, "%s/%s/xenosaga-pc", lp_home(), fallback);
}

void lp_config_dir(char *out, size_t size) { xdg(out, size, "XDG_CONFIG_HOME", ".config"); }
void lp_data_dir(char *out, size_t size) { xdg(out, size, "XDG_DATA_HOME", ".local/share"); }

void lp_exe_dir(char *out, size_t size)
{
    char buf[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    char *s;

    if (n <= 0) {
        snprintf(out, size, ".");
        return;
    }
    buf[n] = 0;
    s = strrchr(buf, '/');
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
    for (size_t i = 1; i <= n; i++) {
        if (tmp[i] == '/' || tmp[i] == 0) {
            char c = tmp[i];

            tmp[i] = 0;
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
                return -1;
            tmp[i] = c;
        }
    }
    return lp_isdir(path) ? 0 : -1;
}

int lp_isfile(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

int lp_isdir(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

long long lp_filesize(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0 ? (long long)st.st_size : -1;
}

int lp_replace(const char *from, const char *to) { return rename(from, to); }
int lp_remove(const char *path) { return unlink(path); }

int lp_cpus(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);

    return n > 0 ? (int)n : 1;
}

void lp_setenv(const char *name, const char *value)
{
    if (value)
        setenv(name, value, 1);
    else
        unsetenv(name);
}

int lp_writable_dir(const char *path) { return access(path, W_OK | X_OK) == 0; }

struct LpProc {
    pid_t pid;
    int in, out;
    char buf[4096];
    int len;
};

LpProc *lp_spawn(const char *const argv[], int pipe_in, int pipe_out, const char *err_log)
{
    int pin[2] = { -1, -1 }, pout[2] = { -1, -1 };
    LpProc *p = calloc(1, sizeof(*p));

    signal(SIGPIPE, SIG_IGN);           /* a dead ffmpeg must not end the launcher */
    if (!p)
        return NULL;
    if ((pipe_in && pipe(pin) != 0) || (pipe_out && pipe(pout) != 0)) {
        free(p);
        return NULL;
    }
    p->pid = fork();
    if (p->pid < 0) {
        free(p);
        return NULL;
    }
    if (p->pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        int err = err_log ? open(err_log, O_WRONLY | O_CREAT | O_APPEND, 0644) : -1;

        signal(SIGPIPE, SIG_DFL);
        dup2(pipe_in ? pin[0] : nul, 0);
        dup2(pipe_out ? pout[1] : nul, 1);
        dup2(err >= 0 ? err : nul, 2);
        for (int fd = 3; fd < 256; fd++)
            close(fd);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    if (pipe_in) {
        close(pin[0]);
        p->in = pin[1];
        fcntl(p->in, F_SETFD, FD_CLOEXEC);
    } else {
        p->in = -1;
    }
    if (pipe_out) {
        close(pout[1]);
        p->out = pout[0];
        fcntl(p->out, F_SETFD, FD_CLOEXEC);
    } else {
        p->out = -1;
    }
    return p;
}

int lp_proc_write(LpProc *p, const void *data, size_t n)
{
    const char *d = data;

    while (n) {
        ssize_t w = write(p->in, d, n);

        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return 0;
        d += w;
        n -= (size_t)w;
    }
    return 1;
}

void lp_proc_close_in(LpProc *p)
{
    if (p->in >= 0)
        close(p->in);
    p->in = -1;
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
        if (p->out < 0)
            return 0;
        {
            ssize_t r = read(p->out, p->buf + p->len, sizeof(p->buf) - (size_t)p->len);

            if (r < 0 && errno == EINTR)
                continue;
            if (r <= 0) {
                close(p->out);
                p->out = -1;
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
    int status = 0;

    lp_proc_close_in(p);
    if (p->out >= 0)
        close(p->out);
    while (waitpid(p->pid, &status, 0) < 0 && errno == EINTR)
        ;
    free(p);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}

void lp_proc_kill(LpProc *p) { kill(p->pid, SIGKILL); }

int lp_exec(const char *const argv[])
{
    execvp(argv[0], (char *const *)argv);
    return -1;
}

static int cmp_ent(const void *a, const void *b)
{
    const LpDirEnt *x = a, *y = b;

    if (x->is_dir != y->is_dir)
        return y->is_dir - x->is_dir;
    return strcasecmp(x->name, y->name);
}

int lp_list_dir(const char *dir, LpDirEnt **out)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    LpDirEnt *v = NULL;
    int n = 0, cap = 0;

    *out = NULL;
    if (!d)
        return -1;
    while ((e = readdir(d)) != NULL) {
        char path[LP_PATH];

        if (e->d_name[0] == '.')
            continue;
        if (n == cap) {
            LpDirEnt *nv = realloc(v, (size_t)(cap = cap ? cap * 2 : 64) * sizeof(*v));

            if (!nv)
                break;
            v = nv;
        }
        snprintf(path, sizeof(path), "%s/%s", strcmp(dir, "/") ? dir : "", e->d_name);
        snprintf(v[n].name, sizeof(v[n].name), "%s", e->d_name);
        v[n].is_dir = lp_isdir(path);
        n++;
    }
    closedir(d);
    qsort(v, (size_t)n, sizeof(*v), cmp_ent);
    *out = v;
    return n;
}

int lp_roots(LpDirEnt **out)
{
    const char *cands[8];
    char media[LP_PATH], runmedia[LP_PATH];
    int n = 0, k = 0;
    LpDirEnt *v = calloc(8, sizeof(*v));
    const char *user = getenv("USER");

    snprintf(media, sizeof(media), "/media/%s", user ? user : "");
    snprintf(runmedia, sizeof(runmedia), "/run/media/%s", user ? user : "");
    cands[n++] = lp_home();
    cands[n++] = runmedia;
    cands[n++] = media;
    cands[n++] = "/mnt";
    cands[n++] = "/";
    for (int i = 0; i < n && v; i++)
        if (lp_isdir(cands[i])) {
            snprintf(v[k].name, sizeof(v[k].name), "%s", cands[i]);
            v[k++].is_dir = 1;
        }
    *out = v;
    return k;
}
