/*
 * fuxid - minimal file/exec daemon for Fuxi iOS bring-up.
 *
 * Line protocol, one command per line, NUL-free, terminated by '\n':
 *   AUTH <token>                  -> OK | ERR auth
 *   VERSION                       -> OK fuxid 1
 *   PWD                           -> OK <cwd>
 *   STAT <path>                   -> OK <mode-octal> <uid> <gid> <size> <mtime>
 *   LS <path>                     -> OK <n>\n then n lines: <type> <mode> <size> <name>
 *   GET <path>                    -> OK <size> then raw bytes
 *   PUT <path> <size> [mode]      -> OK <size> then client sends exactly <size> bytes
 *   MKDIR <path>                  -> OK
 *   RM <path>                     -> OK
 *   MV <src> <dst>                -> OK
 *   CHMOD <octal> <path>          -> OK
 *   CHOWN <uid> <gid> <path>      -> OK
 *   SYNC                          -> OK
 *   EXEC <path> [arg...]          -> OK <exit-status>
 *   REBOOT                        -> OK ; reboots shortly after
 *   QUIT                          -> OK
 *
 * The token comes from /usr/local/etc/fuxid.token (optional). If the file is
 * missing the daemon accepts any token, which is only sane on a lab device.
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LINE_MAX_LEN 4096
#define CHUNK 262144
#define DEFAULT_PORT 2022
#define TOKEN_PATH "/usr/local/etc/fuxid.token"
#define LOG_PATH "/private/var/log/fuxid.log"

static char g_token[256];
static int g_have_token = 0;

static void logf_(const char *fmt, ...) {
    va_list ap;
    FILE *f = fopen(LOG_PATH, "a");
    if (!f) return;
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d ", tmv.tm_year + 1900, tmv.tm_mon + 1,
            tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static int write_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t len) {
    char *p = (char *)buf;
    while (len) {
        ssize_t n = read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static void reply(int fd, const char *fmt, ...) {
    char buf[LINE_MAX_LEN];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    buf[n++] = '\n';
    write_all(fd, buf, (size_t)n);
}

static void ok(int fd) { write_all(fd, "OK\n", 3); }
static void err(int fd, const char *what) { reply(fd, "ERR %s", what); }

static int mkdirs(const char *path, mode_t mode) {
    char tmp[LINE_MAX_LEN];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] != '/') continue;
        tmp[i] = 0;
        if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
        tmp[i] = '/';
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int send_file(int fd, const char *path) {
    int in = open(path, O_RDONLY);
    if (in < 0) { err(fd, strerror(errno)); return -1; }
    struct stat st;
    if (fstat(in, &st) != 0) { close(in); err(fd, strerror(errno)); return -1; }
    reply(fd, "OK %lld", (long long)st.st_size);
    char *buf = malloc(CHUNK);
    if (!buf) { close(in); return -1; }
    long long sent = 0;
    for (;;) {
        ssize_t n = read(in, buf, CHUNK);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf); close(in);
            return -1;
        }
        if (n == 0) break;
        if (write_all(fd, buf, (size_t)n) != 0) { free(buf); close(in); return -1; }
        sent += n;
    }
    free(buf);
    close(in);
    logf_("GET %s %lld bytes", path, sent);
    return 0;
}

static int mkdirs_parent(const char *path) {
    char dir[LINE_MAX_LEN];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(dir)) return -1;
    memcpy(dir, path, len + 1);
    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir) return 0;
    *slash = 0;
    return mkdirs(dir, 0755);
}

static int recv_file(int fd, const char *path, long long size, int mode) {
    if (mkdirs_parent(path) != 0) { err(fd, strerror(errno)); return -1; }
    int out = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode ? mode : 0644);
    if (out < 0) { err(fd, strerror(errno)); return -1; }
    char *buf = malloc(CHUNK);
    if (!buf) { close(out); return -1; }
    long long left = size;
    while (left > 0) {
        size_t want = (size_t)(left > CHUNK ? CHUNK : left);
        if (read_all(fd, buf, want) != 0) { free(buf); close(out); return -1; }
        if (write_all(out, buf, want) != 0) { free(buf); close(out); return -1; }
        left -= (long long)want;
    }
    free(buf);
    fsync(out);
    close(out);
    ok(fd);
    logf_("PUT %s %lld bytes mode=%04o", path, size, mode);
    return 0;
}

static int cmd_ls(int fd, const char *path) {
    DIR *d = opendir(path);
    if (!d) { err(fd, strerror(errno)); return -1; }
    struct dirent *de;
    char *lines = NULL;
    size_t used = 0, cap = 0;
    int n = 0;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char full[LINE_MAX_LEN];
        snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        char kind = S_ISDIR(st.st_mode) ? 'd' : (S_ISLNK(st.st_mode) ? 'l' : '-');
        char line[LINE_MAX_LEN];
        int len = snprintf(line, sizeof(line), "%c %04o %lld %s\n", kind,
                           (unsigned)(st.st_mode & 07777), (long long)st.st_size, de->d_name);
        if (used + (size_t)len + 1 > cap) {
            cap = (cap ? cap * 2 : 65536) + (size_t)len + 1;
            char *tmp = realloc(lines, cap);
            if (!tmp) break;
            lines = tmp;
        }
        memcpy(lines + used, line, (size_t)len);
        used += (size_t)len;
        n++;
    }
    closedir(d);
    reply(fd, "OK %d", n);
    if (lines && used) write_all(fd, lines, used);
    free(lines);
    return 0;
}

static int cmd_exec(int fd, char *args) {
    char *argv[64];
    int argc = 0;
    char *save = NULL;
    for (char *tok = strtok_r(args, " \t", &save); tok && argc < 63; tok = strtok_r(NULL, " \t", &save))
        argv[argc++] = tok;
    argv[argc] = NULL;
    if (argc == 0) { err(fd, "usage"); return -1; }
    pid_t pid = fork();
    if (pid < 0) { err(fd, strerror(errno)); return -1; }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) { dup2(devnull, 0); dup2(devnull, 1); dup2(devnull, 2); }
        execv(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    reply(fd, "OK %d", code);
    logf_("EXEC %s -> %d", argv[0], code);
    return 0;
}

static int handle(int fd) {
    char line[LINE_MAX_LEN];
    size_t used = 0;
    int authed = !g_have_token;
    for (;;) {
        used = 0;
        for (;;) {
            if (used + 1 >= sizeof(line)) { err(fd, "line too long"); return -1; }
            char c;
            ssize_t n = read(fd, &c, 1);
            if (n < 0) { if (errno == EINTR) continue; return -1; }
            if (n == 0) return -1;
            if (c == '\r') continue;
            if (c == '\n') break;
            line[used++] = c;
        }
        line[used] = 0;
        if (used == 0) continue;

        char *sp = strchr(line, ' ');
        char *arg = sp ? sp + 1 : NULL;
        if (sp) *sp = 0;

        if (!strcmp(line, "AUTH")) {
            if (!arg) { err(fd, "usage"); continue; }
            if (!g_have_token || !strcmp(arg, g_token)) { authed = 1; ok(fd); }
            else { err(fd, "auth"); logf_("AUTH rejected from client"); }
            continue;
        }
        if (!strcmp(line, "QUIT")) { ok(fd); return -1; }
        if (!authed) { err(fd, "auth required"); continue; }

        if (!strcmp(line, "VERSION")) { reply(fd, "OK fuxid 1"); continue; }
        if (!strcmp(line, "PWD")) {
            char cwd[LINE_MAX_LEN];
            reply(fd, "OK %s", getcwd(cwd, sizeof(cwd)) ? cwd : "?");
            continue;
        }
        if (!strcmp(line, "SYNC")) { sync(); ok(fd); continue; }
        if (!strcmp(line, "REBOOT")) {
            ok(fd);
            logf_("REBOOT requested");
            sync();
            sleep(1);
            if (fork() == 0) {
                char *const av[] = {"/sbin/reboot", NULL};
                execv(av[0], av);
                _exit(1);
            }
            continue;
        }
        if (!strcmp(line, "STAT")) {
            if (!arg) { err(fd, "usage"); continue; }
            struct stat st;
            if (stat(arg, &st) != 0) { err(fd, strerror(errno)); continue; }
            reply(fd, "OK %04o %u %u %lld %lld", (unsigned)(st.st_mode & 07777),
                  (unsigned)st.st_uid, (unsigned)st.st_gid, (long long)st.st_size,
                  (long long)st.st_mtime);
            continue;
        }
        if (!strcmp(line, "LS")) { cmd_ls(fd, arg ? arg : "."); continue; }
        if (!strcmp(line, "GET")) {
            if (!arg) { err(fd, "usage"); continue; }
            send_file(fd, arg);
            continue;
        }
        if (!strcmp(line, "PUT")) {
            if (!arg) { err(fd, "usage"); continue; }
            char *sp2 = strrchr(arg, ' ');
            if (!sp2) { err(fd, "usage"); continue; }
            *sp2 = 0;
            long long size = atoll(sp2 + 1);
            if (recv_file(fd, arg, size, 0) != 0) return -1;
            continue;
        }
        if (!strcmp(line, "MKDIR")) {
            if (!arg) { err(fd, "usage"); continue; }
            if (mkdirs(arg, 0755) != 0) err(fd, strerror(errno)); else ok(fd);
            continue;
        }
        if (!strcmp(line, "RM")) {
            if (!arg) { err(fd, "usage"); continue; }
            struct stat st;
            if (lstat(arg, &st) == 0 && S_ISDIR(st.st_mode)) {
                /* no shell available: remove directory only when empty */
                if (rmdir(arg) != 0) err(fd, strerror(errno)); else ok(fd);
            } else if (unlink(arg) != 0) err(fd, strerror(errno));
            else ok(fd);
            continue;
        }
        if (!strcmp(line, "MV")) {
            char *dst = arg ? strchr(arg, ' ') : NULL;
            if (!dst) { err(fd, "usage"); continue; }
            *dst++ = 0;
            if (rename(arg, dst) != 0) err(fd, strerror(errno)); else ok(fd);
            continue;
        }
        if (!strcmp(line, "CHMOD")) {
            char *p2 = arg ? strchr(arg, ' ') : NULL;
            if (!p2) { err(fd, "usage"); continue; }
            *p2++ = 0;
            if (chmod(p2, (mode_t)strtol(arg, NULL, 8)) != 0) err(fd, strerror(errno)); else ok(fd);
            continue;
        }
        if (!strcmp(line, "CHOWN")) {
            char *p2 = arg ? strchr(arg, ' ') : NULL;
            char *p3 = p2 ? strchr(p2 + 1, ' ') : NULL;
            if (!p3) { err(fd, "usage"); continue; }
            *p2 = 0; *p3 = 0;
            if (chown(p3 + 1, (uid_t)atoi(arg), (gid_t)atoi(p2 + 1)) != 0) err(fd, strerror(errno)); else ok(fd);
            continue;
        }
        if (!strcmp(line, "EXEC")) {
            if (!arg) { err(fd, "usage"); continue; }
            cmd_exec(fd, arg);
            continue;
        }
        err(fd, "unknown command");
    }
}

int main(int argc, char **argv) {
    int port = DEFAULT_PORT;
    if (argc > 1) port = atoi(argv[1]);

    signal(SIGPIPE, SIG_IGN);

    FILE *tf = fopen(TOKEN_PATH, "r");
    if (tf) {
        if (fgets(g_token, sizeof(g_token), tf)) {
            size_t len = strlen(g_token);
            while (len && (g_token[len - 1] == '\n' || g_token[len - 1] == '\r')) g_token[--len] = 0;
            g_have_token = len > 0;
        }
        fclose(tf);
    }

    chdir("/");

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { logf_("socket: %s", strerror(errno)); return 1; }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        logf_("bind %d: %s", port, strerror(errno));
        return 1;
    }
    if (listen(srv, 8) != 0) { logf_("listen: %s", strerror(errno)); return 1; }
    logf_("fuxid listening on port %d (token %s)", port, g_have_token ? "required" : "none");

    for (;;) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int fd = accept(srv, (struct sockaddr *)&peer, &plen);
        if (fd < 0) {
            if (errno == EINTR) continue;
            logf_("accept: %s", strerror(errno));
            continue;
        }
        int nodelay = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        logf_("client %s", inet_ntoa(peer.sin_addr));
        pid_t pid = fork();
        if (pid == 0) {
            close(srv);
            handle(fd);
            close(fd);
            _exit(0);
        }
        close(fd);
        if (pid < 0) { /* fork failed: serve inline */ handle(fd); close(fd); }
        else { int st; waitpid(pid, &st, WNOHANG); }
    }
}
