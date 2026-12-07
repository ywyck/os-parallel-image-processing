/* auth.c —— 账号表与内存会话（同学 A）
 *
 * 账号表位于自建文件系统的 /meta/users，每行 "user:pass:role"，
 * role 取 admin / user。首次启动时写入默认账号，可用文本工具改。
 * 会话令牌只保存在服务端内存中，服务重启后客户端需要重新登录。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "server.h"

#include "fs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define AUTH_MAX_SESSIONS 128
#define TOKEN_LEN 32

typedef struct sess {
    char     token[TOKEN_LEN + 1];
    char     user[SRV_NAME_MAX];
    int      role;
    uint64_t created_ms;
    struct sess *next;
} sess_t;

static sess_t *g_sessions = NULL;
static pthread_mutex_t g_slock = PTHREAD_MUTEX_INITIALIZER;

static const char *DEFAULT_USERS =
    "# user:pass:role\n"
    "admin:admin123:admin\n"
    "user:user123:user\n"
    "alice:alice123:user\n"
    "bob:bob123:user\n";

int auth_init_users(void) {
    if (fs_exists(SRV_FILE_USERS)) return 0;
    int rc = fs_write_atomic(SRV_FILE_USERS, DEFAULT_USERS, strlen(DEFAULT_USERS));
    if (rc == 0) LOGI("已写入默认账号表 %s（admin/admin123, user/user123）", SRV_FILE_USERS);
    return rc;
}

int auth_login(const char *user, const char *pass, int *role_out) {
    if (!user || !pass || !*user) return -EINVAL;

    uint8_t *data = NULL;
    size_t len = 0;
    int rc = fs_read_verified(SRV_FILE_USERS, (void **)&data, &len);
    if (rc != 0) rc = fs_read_file(SRV_FILE_USERS, (void **)&data, &len);
    if (rc != 0) return rc;

    char *text = (char *)malloc(len + 1);
    if (!text) {
        free(data);
        return -ENOMEM;
    }
    memcpy(text, data, len);
    text[len] = 0;
    free(data);

    int found = 0;
    int role = ROLE_USER;
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (line[0] == '#' || line[0] == 0) continue;
        char *c1 = strchr(line, ':');
        if (!c1) continue;
        *c1 = 0;
        char *c2 = strchr(c1 + 1, ':');
        if (!c2) continue;
        *c2 = 0;
        const char *u = line, *p = c1 + 1, *r = c2 + 1;
        if (strcmp(u, user) == 0 && strcmp(p, pass) == 0) {
            found = 1;
            role = (strcmp(r, "admin") == 0) ? ROLE_ADMIN : ROLE_USER;
            break;
        }
    }
    free(text);
    if (!found) return -EACCES;
    if (role_out) *role_out = role;
    return 0;
}

static void gen_token(char *out, size_t n) {
    static const char hex[] = "0123456789abcdef";
    uint8_t raw[TOKEN_LEN / 2];
    int got = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        got = (read(fd, raw, sizeof raw) == (ssize_t)sizeof raw);
        close(fd);
    }
    if (!got) {
        static uint64_t seed = 0;
        if (!seed) seed = now_ms() ^ ((uint64_t)getpid() << 32) ^ (uint64_t)(uintptr_t)&seed;
        for (size_t i = 0; i < sizeof raw; i++) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            raw[i] = (uint8_t)(seed >> 33);
        }
    }
    size_t i = 0;
    for (; i < sizeof raw && (i * 2 + 1) < n; i++) {
        out[i * 2] = hex[raw[i] >> 4];
        out[i * 2 + 1] = hex[raw[i] & 0xF];
    }
    out[i * 2] = 0;
}

int auth_session_create(const char *user, int role, char *token_out, size_t n) {
    if (!user || !token_out || n < TOKEN_LEN + 1) return -EINVAL;
    sess_t *s = (sess_t *)calloc(1, sizeof *s);
    if (!s) return -ENOMEM;
    gen_token(s->token, sizeof s->token);
    str_copy(s->user, sizeof s->user, user);
    s->role = role;
    s->created_ms = now_ms();

    pthread_mutex_lock(&g_slock);
    /* 会话数超限时淘汰最旧的 */
    int count = 0;
    sess_t *oldest = NULL;
    for (sess_t *p = g_sessions; p; p = p->next) {
        count++;
        if (!oldest || p->created_ms < oldest->created_ms) oldest = p;
    }
    if (count >= AUTH_MAX_SESSIONS && oldest) {
        sess_t **pp = &g_sessions;
        while (*pp && *pp != oldest) pp = &(*pp)->next;
        if (*pp) {
            *pp = oldest->next;
            free(oldest);
        }
    }
    s->next = g_sessions;
    g_sessions = s;
    pthread_mutex_unlock(&g_slock);

    str_copy(token_out, n, s->token);
    return 0;
}

int auth_session_lookup(const char *token, char *user_out, size_t n, int *role_out) {
    if (!token || !*token) return -EINVAL;
    int rc = -ENOENT;
    pthread_mutex_lock(&g_slock);
    for (sess_t *p = g_sessions; p; p = p->next) {
        if (strcmp(p->token, token) == 0) {
            if (user_out) str_copy(user_out, n, p->user);
            if (role_out) *role_out = p->role;
            rc = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_slock);
    return rc;
}

void auth_session_destroy(const char *token) {
    if (!token || !*token) return;
    pthread_mutex_lock(&g_slock);
    sess_t **pp = &g_sessions;
    while (*pp) {
        if (strcmp((*pp)->token, token) == 0) {
            sess_t *dead = *pp;
            *pp = dead->next;
            free(dead);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_slock);
}

void auth_session_clear(void) {
    pthread_mutex_lock(&g_slock);
    sess_t *p = g_sessions;
    while (p) {
        sess_t *n = p->next;
        free(p);
        p = n;
    }
    g_sessions = NULL;
    pthread_mutex_unlock(&g_slock);
}
