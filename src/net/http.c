/* http.c —— 可视化前端用的 HTTP JSON API + 静态文件服务（同学 D）
 *
 * 路由一览（token 通过 Authorization: Bearer 或 ?token= 传递）
 *   GET  /api/login?user=&pass=        登录，返回 {ok,token,user,role}
 *   GET  /api/state                    全局状态快照（worker/队列/作业/指标/缓存/文件系统）
 *   GET  /api/jobs?owner=              作业列表（普通用户只能看自己的）
 *   GET  /api/job?id=N                 作业详情（含全部图块状态）
 *   GET  /api/history?job=N&tile=K     单个图块的执行历史
 *   GET  /api/tile?job=N&idx=K         图块已提交像素（原始字节，响应头给出宽高与通道数）
 *   GET  /api/image?job=N&which=0|1    输入图 / 结果图（BMP）
 *   GET  /api/events?since=N           增量事件流
 *   GET  /api/timeline?window_ms=&job=&limit=  进程时间线（按账号隔离，job 可选）
 *   GET  /api/metrics                  指标
 *   POST /api/submit?op=&priority=     请求体即图像文件字节
 *   POST /api/admin?cmd=...            管理操作（需管理员）
 *   GET  /                             静态页面（web_root）
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "server.h"
#include "proto.h"

#include "fs.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define HTTP_MAX_HEAD   16384
#define HTTP_MAX_BODY   (64u * 1024u * 1024u)
#define HTTP_MAX_QUERY  32

static int g_listen = -1;
static pthread_t g_accept;
static volatile int g_stop = 0;
static int g_started = 0;
static char g_webroot[512] = "web";

typedef struct {
    char key[64];
    char val[256];
} qparam_t;

typedef struct {
    char method[8];
    char path[512];
    char query[1024];
    int fs_bad_query;
    qparam_t q[HTTP_MAX_QUERY];
    int  nq;
    char token[80];
    size_t content_len;
} req_t;

/* =====================================================================
 *                          小工具
 * ===================================================================== */

static void url_decode(char *s) {
    char *o = s;
    for (char *p = s; *p; p++) {
        if (*p == '%' && p[1] && p[2]) {
            char hex[3] = {p[1], p[2], 0};
            *o++ = (char)strtol(hex, NULL, 16);
            p += 2;
        } else if (*p == '+') {
            *o++ = ' ';
        } else {
            *o++ = *p;
        }
    }
    *o = 0;
}

static void parse_query(req_t *r) {
    r->nq = 0;
    char buf[1024];
    str_copy(buf, sizeof buf, r->query);
    char *save = NULL;
    for (char *kv = strtok_r(buf, "&", &save); kv && r->nq < HTTP_MAX_QUERY;
         kv = strtok_r(NULL, "&", &save)) {
        char *eq = strchr(kv, '=');
        if (eq) *eq = 0;
        str_copy(r->q[r->nq].key, sizeof r->q[r->nq].key, kv);
        str_copy(r->q[r->nq].val, sizeof r->q[r->nq].val, eq ? eq + 1 : "");
        url_decode(r->q[r->nq].val);
        r->nq++;
    }
}

static const char *qget(const req_t *r, const char *key) {
    for (int i = 0; i < r->nq; i++)
        if (str_eq(r->q[i].key, key)) return r->q[i].val;
    return NULL;
}

static long qget_int(const req_t *r, const char *key, long def) {
    const char *v = qget(r, key);
    if (!v || !*v) return def;
    return strtol(v, NULL, 10);
}

static void send_raw(int fd, int code, const char *status, const char *ctype, const void *body,
                     size_t len, const char *extra_headers) {
    char head[1024];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Access-Control-Allow-Origin: *\r\n"
                     "Access-Control-Allow-Headers: Authorization, Content-Type\r\n"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n"
                     "%s"
                     "\r\n",
                     code, status, ctype, len, extra_headers ? extra_headers : "");
    if (n > 0) write_all(fd, head, (size_t)n);
    if (len && body) write_all(fd, body, len);
}

static void send_json(int fd, int code, const char *status, buf_t *b) {
    send_raw(fd, code, status, "application/json; charset=utf-8", b->data, b->len, NULL);
}

static void send_err(int fd, int code, const char *status, const char *msg) {
    buf_t b;
    buf_init(&b);
    buf_append_str(&b, "{\n  \"error\": ");
    json_str(&b, msg);
    buf_append_str(&b, "\n}\n");
    send_json(fd, code, status, &b);
    buf_free(&b);
}

/* =====================================================================
 *                          静态文件
 * ===================================================================== */

static const char *mime_of(const char *path) {
    if (str_ends_with(path, ".html") || str_ends_with(path, ".htm")) return "text/html; charset=utf-8";
    if (str_ends_with(path, ".js")) return "application/javascript; charset=utf-8";
    if (str_ends_with(path, ".css")) return "text/css; charset=utf-8";
    if (str_ends_with(path, ".json")) return "application/json; charset=utf-8";
    if (str_ends_with(path, ".png")) return "image/png";
    if (str_ends_with(path, ".jpg") || str_ends_with(path, ".jpeg")) return "image/jpeg";
    if (str_ends_with(path, ".svg")) return "image/svg+xml";
    if (str_ends_with(path, ".ico")) return "image/x-icon";
    return "application/octet-stream";
}

static void serve_static(int fd, const char *path) {
    if (strstr(path, "..")) {
        send_err(fd, 400, "Bad Request", "非法路径");
        return;
    }
    char full[1024];
    if (str_eq(path, "/") || !*path) path = "/index.html";
    snprintf(full, sizeof full, "%s%s", g_webroot, path);

    FILE *f = fopen(full, "rb");
    if (!f) {
        send_err(fd, 404, "Not Found", "文件不存在");
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0 || sz > 16 * 1024 * 1024) {
        fclose(f);
        send_err(fd, 500, "Internal Server Error", "文件过大或读取失败");
        return;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz ? (size_t)sz : 1);
    if (!buf) {
        fclose(f);
        send_err(fd, 500, "Internal Server Error", "内存不足");
        return;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    send_raw(fd, 200, "OK", mime_of(full), buf, got, NULL);
    free(buf);
}

/* =====================================================================
 *                          路由
 * ===================================================================== */

/* Filesystem-only parser: literal ASCII decimal values, no URL escapes. */
static int fs_uint(const char *value, uint64_t limit, uint64_t *out) {
    if (!*value) return -EINVAL;
    uint64_t n = 0;
    for (const char *p=value; *p; ++p) {
        if (*p<'0' || *p>'9' || n > (limit-(unsigned)(*p-'0'))/10) return -EINVAL;
        n=n*10+(unsigned)(*p-'0');
    }
    *out=n; return 0;
}

static int p2_hex(unsigned char c) {
    if(c>='0' && c<='9')return c-'0';
    if(c>='a' && c<='f')return c-'a'+10;
    if(c>='A' && c<='F')return c-'A'+10;
    return -1;
}
static int p2_path_decode(const char *src,char *out,size_t capacity) {
    size_t n=0;
    while(*src){unsigned char c=(unsigned char)*src++;
        if(c=='%'){if(!src[0] || !src[1])return -EINVAL;
    int a=p2_hex(src[0]),b=p2_hex(src[1]);if(a<0 || b<0)return -EINVAL;
    c=(unsigned char)(a*16+b);src+=2;}
        else if(c=='+')return -EINVAL;
        if(c<32 || c==127 || n+1>=capacity)return -EINVAL;
    out[n++]=(char)c;
    }out[n]=0;return n && out[0]=='/'?0:-EINVAL;
}
static void fs_p2_route(int fd,const req_t *r,int kind) {
    const char *keys[]={"path","start","limit","generation","include_counts","level","child","count","inode","inode_generation","offset","logical_start","job","tile"};
#define PB(x) (1u<<(x))
    uint32_t allowed=PB(P2_GEN),required=0;
    if(kind!=4){allowed|=PB(P2_PATH);required|=PB(P2_PATH);}
    if(kind==0)allowed|=PB(P2_START)|PB(P2_LIMIT);
    if(kind==0 || kind==1)allowed|=PB(P2_INODE)|PB(P2_IGEN);
    if(kind==1)allowed|=PB(P2_COUNTS);
    if(kind==2){allowed|=PB(P2_LEVEL)|PB(P2_CHILD)|PB(P2_START)|PB(P2_COUNT)|PB(P2_INODE)|PB(P2_IGEN);required|=PB(P2_LEVEL)|PB(P2_START)|PB(P2_COUNT);}
    if(kind==3)allowed|=PB(P2_OFFSET)|PB(P2_LOGICAL)|PB(P2_COUNT)|PB(P2_INODE)|PB(P2_IGEN);
    if(kind==4){allowed|=PB(P2_JOB)|PB(P2_TILE);required|=PB(P2_JOB);}
    fs_p2_request_t q={0};q.values[P2_LIMIT]=128;int bad=r->fs_bad_query;
    char query[sizeof r->query];str_copy(query,sizeof query,r->query);
    for(char *p=query;*p && !bad;){char *next=strchr(p,'&');if(next){*next++=0;if(!*next)bad=1;}
        char *eq=strchr(p,'=');if(!eq){bad=1;break;}*eq++=0;unsigned k;
        for(k=0;k<P2_FIELDS;++k)if(!strcmp(p,keys[k]))break;
        if(k==P2_FIELDS || !(allowed&PB(k)) || (q.seen&PB(k))){bad=1;break;}q.seen|=PB(k);
        if(k==P2_PATH)bad|=!!p2_path_decode(eq,q.path,sizeof q.path);
        else if(k==P2_LEVEL){if(strcmp(eq,"single") && strcmp(eq,"double_root") && strcmp(eq,"double_child"))bad=1;else str_copy(q.level,sizeof q.level,eq);}
        else if(fs_uint(eq,(k==P2_GEN || k==P2_IGEN || k==P2_OFFSET || k==P2_LOGICAL)?UINT64_MAX:UINT32_MAX,&q.values[k]))bad=1;
        if(!next)break;
        p=next;
    }
    if((q.seen&required)!=required)bad=1;
    if(!!(q.seen&PB(P2_INODE))!=!!(q.seen&PB(P2_IGEN)))bad=1;
    if((q.seen&PB(P2_INODE)) && (!q.values[P2_INODE] || !q.values[P2_IGEN]))bad=1;
    if(kind==0 && (!q.values[P2_LIMIT] || q.values[P2_LIMIT]>256))bad=1;
    if(kind==1 && q.values[P2_COUNTS]>1)bad=1;
    if(kind==2 && ((!strcmp(q.level,"double_child"))!=!!(q.seen&PB(P2_CHILD)) || q.values[P2_CHILD]>1023 || !q.values[P2_COUNT] || q.values[P2_COUNT]>256))bad=1;
    if(kind==3){if(q.seen&PB(P2_OFFSET)){if(q.seen&(PB(P2_LOGICAL)|PB(P2_COUNT)))bad=1;}else if((q.seen&(PB(P2_LOGICAL)|PB(P2_COUNT)))!=(PB(P2_LOGICAL)|PB(P2_COUNT)) || !q.values[P2_COUNT] || q.values[P2_COUNT]>256)bad=1;}
    if(bad){send_err(fd,400,"Bad Request","非法 P2 查询参数");return;}
    buf_t out;buf_init(&out);int rc=srv_fs_p2_json(&out,kind,&q);
    if(!rc)send_json(fd,200,"OK",&out);
    else if(rc==-ENODEV)send_err(fd,503,"Service Unavailable","未挂载或正在恢复");
    else if(rc==-ESTALE)send_err(fd,409,"Conflict","对象身份或挂载代际变化");
    else if(rc==-ENOENT)send_err(fd,404,"Not Found","对象不存在或图块尚未提交");
    else if(rc==-EINVAL || rc==-ENAMETOOLONG || rc==-ENOTDIR)send_err(fd,400,"Bad Request","路径或查询范围无效");
    else if(rc==-E2BIG)send_err(fd,400,"Bad Request","观测扫描预算超限");
    else send_err(fd,500,"Internal Server Error","元数据损坏或读取失败");
    buf_free(&out);
#undef PB
}

static void fs_cache_route(int fd,const req_t *r) {
    uint64_t values[]={16,16,0};unsigned seen=0;int bad=r->fs_bad_query;
    char query[sizeof r->query];str_copy(query,sizeof query,r->query);
    for(char *p=query;*p && !bad;){
        char *next=strchr(p,'&');if(next){*next++=0;if(!*next)bad=1;}
        char *eq=strchr(p,'=');if(!eq){bad=1;break;}*eq++=0;
        unsigned k=!strcmp(p,"head_limit")?0:!strcmp(p,"tail_limit")?1:!strcmp(p,"generation")?2:3;
        if(k==3 || (seen&(1u<<k))){bad=1;break;}seen|=1u<<k;
        if(fs_uint(eq,k==2?UINT64_MAX:UINT32_MAX,&values[k]))bad=1;
        if(!next)break;
        p=next;
    }
    if(bad || values[0]>128 || values[1]>128){send_err(fd,400,"Bad Request","Invalid cache query");return;}
    buf_t out;buf_init(&out);int rc=srv_fs_cache_json(&out,(uint32_t)values[0],(uint32_t)values[1],!!(seen&4),values[2]);
    if(!rc)send_json(fd,200,"OK",&out);
    else if(rc==-ENODEV)send_err(fd,503,"Service Unavailable","Filesystem unavailable");
    else if(rc==-ESTALE)send_err(fd,409,"Conflict","Generation mismatch");
    else send_err(fd,500,"Internal Server Error","Cache snapshot failed");
    buf_free(&out);
}

static void fs_route(int fd, const req_t *r, int role) {
    if (role != ROLE_ADMIN) { send_err(fd,403,"Forbidden","需要管理员权限"); return; }
    if (!strcmp(r->path,"/api/fs/check")) {
        if (strcmp(r->method,"POST")) { send_err(fd,405,"Method Not Allowed","仅允许 POST"); return; }
        if (r->fs_bad_query || (strcmp(r->query,"action=check") && strcmp(r->query,"action=repair"))) {
            send_err(fd,400,"Bad Request","action 必须为 check 或 repair"); return;
        }
        buf_t out; buf_init(&out);
        int rc=srv_fs_check_json(!strcmp(r->query,"action=repair"),&out);
        if (!rc) send_json(fd,200,"OK",&out);
        else if (rc==-EBUSY) send_err(fd,409,"Conflict","请等待全部作业完成及提交、备份、恢复结束后再检查或修复");
        else send_err(fd,500,"Internal Server Error","检查或备份失败，未完成修复；请查看服务端日志");
        buf_free(&out); return;
    }
    if (strcmp(r->method,"GET")) { send_err(fd,405,"Method Not Allowed","仅允许 GET"); return; }
    if(!strcmp(r->path,"/api/fs/cache")){fs_cache_route(fd,r);return;}
    const char *p2_routes[]={"/api/fs/directory","/api/fs/inode","/api/fs/index","/api/fs/mapping","/api/fs/job-storage"};
    for(int i=0;i<5;++i)if(!strcmp(r->path,p2_routes[i])){fs_p2_route(fd,r,i);return;}
    int overview = !strcmp(r->path,"/api/fs/overview");
    int inodes = !strcmp(r->path,"/api/fs/inodes");
    if (!overview && !inodes && strcmp(r->path,"/api/fs/blocks")) { send_err(fd,404,"Not Found","未知接口"); return; }
    unsigned seen=0; uint64_t start=0,count=0,buckets=0,generation=0; int aggregate=0;
    char query[sizeof r->query]; str_copy(query,sizeof query,r->query);
    int bad=r->fs_bad_query;
    for (char *p=query; *p && !bad;) {
        char *next=strchr(p,'&'); if (next) { *next++=0; if (!*next) bad=1; }
        char *eq=strchr(p,'='); if (!eq || eq==p) { bad=1; break; } *eq++=0;
        unsigned bit=0; uint64_t *dest=NULL,limit=UINT32_MAX;
        if (!strcmp(p,"mode")) {
            bit=1;
            if (!strcmp(eq,"aggregate")) aggregate=1;
            else if (strcmp(eq,"detail")) bad=1;
        } else if (!strcmp(p,"start")) { bit=2; dest=&start; }
        else if (!strcmp(p,"count")) { bit=4; dest=&count; }
        else if (!strcmp(p,"buckets")) { bit=8; dest=&buckets; }
        else if (!strcmp(p,"generation")) { bit=16; dest=&generation; limit=UINT64_MAX; }
        else bad=1;
        if (seen & bit) bad=1;
        seen |= bit;
        if (dest && fs_uint(eq,limit,dest)) bad=1;
        if (!next) break;
        p=next;
    }
    if (overview ? (seen & ~16u) != 0 : ((seen & 7)!=7 || !count || (aggregate ? (!(seen&8) || !buckets || buckets>512 || count>1048576) : ((seen&8) || count>4096)))) bad=1;
    if (bad) { send_err(fd,400,"Bad Request","非法文件系统查询参数"); return; }
    buf_t out; buf_init(&out);
    int rc=overview ? srv_fs_overview_json(&out,!!(seen&16),generation) : srv_fs_bitmap_json(&out,inodes,aggregate,(uint32_t)start,(uint32_t)count,(uint32_t)buckets,!!(seen&16),generation);
    if (!rc) send_json(fd,200,"OK",&out);
    else if (rc==-ENODEV) send_err(fd,503,"Service Unavailable","文件系统未挂载");
    else if (rc==-ESTALE) send_err(fd,409,"Conflict","挂载代际不匹配");
    else if (rc==-EINVAL) send_err(fd,400,"Bad Request","查询范围无效");
    else send_err(fd,500,"Internal Server Error","文件系统查询失败");
    buf_free(&out);
}

static int require_auth(int fd, const req_t *r, char *user, size_t un, int *role) {
    if (!r->token[0]) {
        send_err(fd, 401, "Unauthorized", "缺少令牌，请先登录");
        return -1;
    }
    if (auth_session_lookup(r->token, user, un, role) != 0) {
        send_err(fd, 401, "Unauthorized", "令牌无效或已过期");
        return -1;
    }
    return 0;
}

static void route(int fd, req_t *r, const uint8_t *body, size_t body_len) {
    char user[SRV_NAME_MAX] = "";
    int role = ROLE_USER;

    if (str_eq(r->path, "/api/login")) {
        const char *u = qget(r, "user");
        const char *p = qget(r, "pass");
        if (!u || !p) {
            send_err(fd, 400, "Bad Request", "缺少 user 或 pass");
            return;
        }
        int rr = ROLE_USER;
        if (auth_login(u, p, &rr) != 0) {
            send_err(fd, 403, "Forbidden", "用户名或密码错误");
            return;
        }
        char tk[64];
        if (auth_session_create(u, rr, tk, sizeof tk) != 0) {
            send_err(fd, 500, "Internal Server Error", "创建会话失败");
            return;
        }
        buf_t b;
        buf_init(&b);
        buf_append_str(&b, "{\n  \"ok\": true, \"token\": ");
        json_str(&b, tk);
        buf_append_str(&b, ", \"user\": ");
        json_str(&b, u);
        buf_printf(&b, ", \"role\": \"%s\"\n}\n", rr == ROLE_ADMIN ? "admin" : "user");
        send_json(fd, 200, "OK", &b);
        buf_free(&b);
        srv_emit("LOGIN", 0, 0, 0, -1, 0, "user=%s role=%s (web)", u,
                 rr == ROLE_ADMIN ? "admin" : "user");
        return;
    }

    if (!str_starts_with(r->path, "/api/")) {
        serve_static(fd, r->path);
        return;
    }

    if (require_auth(fd, r, user, sizeof user, &role) != 0) return;
    if (str_starts_with(r->path, "/api/fs/")) { fs_route(fd, r, role); return; }

    buf_t b;
    buf_init(&b);

    if (str_eq(r->path, "/api/state")) {
        srv_state_json(user, role, &b);
        send_json(fd, 200, "OK", &b);
    } else if (str_eq(r->path, "/api/timeline")) {
        uint32_t id = (uint32_t)qget_int(r, "job", 0);
        int rc = id ? srv_job_access(id, user, role) : 0;
        if (rc != 0) {
            send_err(fd, rc == -EACCES ? 403 : 404, rc == -EACCES ? "Forbidden" : "Not Found",
                     rc == -EACCES ? "无权访问他人作业" : "作业不存在");
        } else {
            long window = qget_int(r, "window_ms", 0);
            long limit = qget_int(r, "limit", 800);
            srv_timeline_json(user, role, id, (uint64_t)(window < 0 ? 1000 : window),
                              (int)(limit < 1 ? 1 : limit > 1000 ? 1000 : limit), &b);
            send_json(fd, 200, "OK", &b);
        }
    } else if (str_eq(r->path, "/api/metrics")) {
        srv_metrics_json(&b);
        send_json(fd, 200, "OK", &b);
    } else if (str_eq(r->path, "/api/jobs")) {
        const char *owner = qget(r, "owner");
        if (role != ROLE_ADMIN) owner = user;
        srv_list_jobs_json(owner, &b);
        send_json(fd, 200, "OK", &b);
    } else if (str_eq(r->path, "/api/job")) {
        uint32_t id = (uint32_t)qget_int(r, "id", 0);
        int rc = srv_job_access(id, user, role);
        if (rc != 0) send_err(fd, rc == -EACCES ? 403 : 404, rc == -EACCES ? "Forbidden" : "Not Found",
                              rc == -EACCES ? "无权访问他人作业" : "作业不存在");
        else {
            srv_job_json(id, &b);
            send_json(fd, 200, "OK", &b);
        }
    } else if (str_eq(r->path, "/api/history")) {
        uint32_t id = (uint32_t)qget_int(r, "job", 0);
        uint32_t ti = (uint32_t)qget_int(r, "tile", 0);
        int rc = srv_job_access(id, user, role);
        if (rc != 0) send_err(fd, rc == -EACCES ? 403 : 404, rc == -EACCES ? "Forbidden" : "Not Found",
                              rc == -EACCES ? "无权访问他人作业" : "作业不存在");
        else {
            srv_tile_history_json(id, ti, &b);
            send_json(fd, 200, "OK", &b);
        }
    } else if (str_eq(r->path, "/api/events")) {
        uint64_t since = (uint64_t)qget_int(r, "since", 0);
        srv_events_json(user, role, since, &b);
        send_json(fd, 200, "OK", &b);
    } else if (str_eq(r->path, "/api/tile")) {
        uint32_t id = (uint32_t)qget_int(r, "job", 0);
        uint32_t ti = (uint32_t)qget_int(r, "idx", 0);
        int rc = srv_job_access(id, user, role);
        if (rc != 0) {
            send_err(fd, rc == -EACCES ? 403 : 404, rc == -EACCES ? "Forbidden" : "Not Found",
                     rc == -EACCES ? "无权访问他人作业" : "作业不存在");
        } else {
            int w = 0, h = 0, ch = 0;
            uint8_t *px = NULL;
            rc = srv_tile_pixels(id, ti, &w, &h, &ch, &px);
            if (rc != 0) {
                send_err(fd, 404, "Not Found", "该图块尚未提交");
            } else {
                char extra[128];
                snprintf(extra, sizeof extra, "X-Tile-W: %d\r\nX-Tile-H: %d\r\nX-Tile-Channels: %d\r\n",
                         w, h, ch);
                send_raw(fd, 200, "OK", "application/octet-stream", px, (size_t)w * h * ch, extra);
                free(px);
            }
        }
    } else if (str_eq(r->path, "/api/image")) {
        uint32_t id = (uint32_t)qget_int(r, "job", 0);
        int which = (int)qget_int(r, "which", 1);
        int rc = srv_job_access(id, user, role);
        if (rc != 0) {
            send_err(fd, rc == -EACCES ? 403 : 404, rc == -EACCES ? "Forbidden" : "Not Found",
                     rc == -EACCES ? "无权访问他人作业" : "作业不存在");
        } else {
            uint8_t *data = NULL;
            size_t len = 0;
            rc = srv_image_bmp(id, which, &data, &len);
            if (rc != 0) {
                send_err(fd, 404, "Not Found", which == 1 ? "结果图尚未生成" : "读取输入图失败");
            } else {
                send_raw(fd, 200, "OK", "image/bmp", data, len, NULL);
                free(data);
            }
        }
    } else if (str_eq(r->path, "/api/submit")) {
        const char *opname = qget(r, "op");
        op_t op = opname ? op_from_name(opname) : OP_NONE;
        if (!op_is_valid(op)) {
            send_err(fd, 400, "Bad Request", "op 必须是 gray/invert/blur/sobel");
        } else if (!body || !body_len) {
            send_err(fd, 400, "Bad Request", "请求体为空，请直接上传图像文件");
        } else {
            int priority = (int)qget_int(r, "priority", 0);
            uint32_t job_id = 0;
            char err[256];
            int rc = srv_submit(user, body, body_len, op, priority, &job_id, err, sizeof err);
            if (rc != 0) {
                send_err(fd, 400, "Bad Request", err[0] ? err : "提交失败");
            } else {
                buf_printf(&b, "{\n  \"ok\": true, \"job_id\": %u\n}\n", job_id);
                send_json(fd, 200, "OK", &b);
            }
        }
    } else if (str_eq(r->path, "/api/admin")) {
        if (role != ROLE_ADMIN) {
            send_err(fd, 403, "Forbidden", "需要管理员权限");
        } else {
            const char *cmd = qget(r, "cmd");
            int rc = 0;
            char err[256] = "";
            if (!cmd) rc = -EINVAL;
            else if (str_eq(cmd, ADMIN_KILL_WORKER)) rc = srv_kill_worker((int)qget_int(r, "slot", -1));
            else if (str_eq(cmd, ADMIN_SET_POLICY)) rc = srv_set_policy(qget(r, "policy"));
            else if (str_eq(cmd, ADMIN_SET_DELAY)) rc = srv_set_delay((int)qget_int(r, "ms", 0));
            else if (str_eq(cmd, ADMIN_PAUSE)) rc = srv_pause();
            else if (str_eq(cmd, ADMIN_RESUME)) rc = srv_resume();
            else if (str_eq(cmd, ADMIN_CACHE)) rc = srv_set_cache((uint32_t)qget_int(r, "blocks", 0));
            else if (str_eq(cmd, ADMIN_INJECT)) {
                int slot = (int)qget_int(r, "slot", -1);
                int kind = (int)qget_int(r, "kind", 0);
                if (slot < 0 || slot >= WORKER_MAX) rc = -EINVAL;
                else {
                    sched_inject_fault(slot, kind);
                    snprintf(err, sizeof err, "已为 worker %d 注入故障 %d", slot, kind);
                }
            } else if (str_eq(cmd, ADMIN_BACKUP)) {
                const char *p = qget(r, "path");
                rc = p ? srv_backup(p, err, sizeof err) : -EINVAL;
            } else if (str_eq(cmd, ADMIN_RESTORE)) {
                const char *p = qget(r, "path");
                rc = p ? srv_restore(p, err, sizeof err) : -EINVAL;
            } else rc = -EINVAL;

            if (rc != 0) {
                send_err(fd, 400, "Bad Request", err[0] ? err : "操作失败");
            } else {
                buf_append_str(&b, "{\n  \"ok\": true, \"msg\": ");
                json_str(&b, err);
                buf_append_str(&b, "\n}\n");
                send_json(fd, 200, "OK", &b);
            }
        }
    } else {
        send_err(fd, 404, "Not Found", "未知接口");
    }

    buf_free(&b);
}

/* =====================================================================
 *                          连接处理
 * ===================================================================== */

typedef struct {
    int fd;
} hconn_t;

/**
 * 找到 HTTP 头部的结束位置（含结尾的空行），返回头部总字节数；未找到返回 -1。
 * 需要同时兼容 "\r\n\r\n"（标准）与 "\n\n"（宽松客户端）。
 */
static long find_header_end(const uint8_t *d, size_t n) {
    for (size_t i = 0; i + 1 < n; i++) {
        if (d[i] == '\n' && d[i + 1] == '\n') return (long)(i + 2);
        if (i + 3 < n && d[i] == '\r' && d[i + 1] == '\n' && d[i + 2] == '\r' && d[i + 3] == '\n')
            return (long)(i + 4);
    }
    return -1;
}

static void *http_conn(void *arg) {
    hconn_t *c = (hconn_t *)arg;
    int fd = c->fd;
    free(c);

    buf_t head;
    buf_init(&head);
    char chunk[4096];
    size_t header_end = 0;
    for (;;) {
        long sep = find_header_end(head.data, head.len);
        if (sep >= 0) {
            header_end = (size_t)sep;
            break;
        }
        if (head.len > HTTP_MAX_HEAD) break;
        ssize_t n = read(fd, chunk, sizeof chunk);
        if (n <= 0) break;
        buf_append(&head, chunk, (size_t)n);
    }
    if (!header_end) {
        buf_free(&head);
        close(fd);
        return NULL;
    }

    /* 请求行 */
    char *text = (char *)malloc(header_end + 1);
    if (!text) {
        buf_free(&head);
        close(fd);
        return NULL;
    }
    memcpy(text, head.data, header_end);
    text[header_end] = 0;

    req_t r;
    memset(&r, 0, sizeof r);
    char *line_end = strstr(text, "\r\n");
    if (!line_end) line_end = strchr(text, '\n');
    if (!line_end) {
        free(text);
        buf_free(&head);
        close(fd);
        return NULL;
    }
    *line_end = 0;
    char version[16] = "";
    if (sscanf(text, "%7s %511s %15s", r.method, r.path, version) < 2) {
        free(text);
        buf_free(&head);
        send_err(fd, 400, "Bad Request", "请求行格式错误");
        close(fd);
        return NULL;
    }
    /* Detect truncation before the existing path/query split, for new routes only. */
    const char *target = strchr(text, ' ');
    if (target) {
        while (*target == ' ') ++target;
        const char *end = strchr(target, ' ');
        if (!strncmp(target, "/api/fs/", 8)) {
            if (!end || (size_t)(end-target) >= sizeof r.path ||
                (end && (size_t)(end-target) != strlen(r.path)) ||
                (strcmp(version,"HTTP/1.1") && strcmp(version,"HTTP/1.0"))) r.fs_bad_query=1;
            for (const char *p=target; end && p<end; ++p)
                if ((unsigned char)*p <= 32 || (unsigned char)*p >= 127) r.fs_bad_query=1;
        }
    }
    char *qm = strchr(r.path, '?');
    if (qm) {
        *qm = 0;
        str_copy(r.query, sizeof r.query, qm + 1);
    }
    parse_query(&r);

    /* 头部：逐行解析，兼容 CRLF 与 LF */
    for (char *p = line_end + 1; *p;) {
        while (*p == '\r' || *p == '\n') p++;
        if (!*p) break;
        char *eol = strchr(p, '\n');
        if (!eol) break;
        char *line = p;
        size_t len = (size_t)(eol - line);
        if (len && line[len - 1] == '\r') line[len - 1] = 0;
        *eol = 0;
        if (!*line) { p = eol + 1; continue; }

        char *colon = strchr(line, ':');
        if (colon) {
            *colon = 0;
            char *v = colon + 1;
            while (*v == ' ' || *v == '\t') v++;
            if (strcasecmp(line, "Content-Length") == 0)
                r.content_len = (size_t)strtoul(v, NULL, 10);
            else if (strcasecmp(line, "Authorization") == 0) {
                if (str_starts_with(v, "Bearer ")) str_copy(r.token, sizeof r.token, v + 7);
                else str_copy(r.token, sizeof r.token, v);
            }
        }
        p = eol + 1;
    }
    free(text);

    if (!r.token[0]) {
        const char *t = qget(&r, "token");
        if (t) str_copy(r.token, sizeof r.token, t);
    }
    if (r.content_len > HTTP_MAX_BODY) {
        send_err(fd, 413, "Payload Too Large", "请求体过大");
        buf_free(&head);
        close(fd);
        return NULL;
    }

    /* 请求体 */
    uint8_t *body = NULL;
    size_t body_len = 0;
    if (r.content_len) {
        body = (uint8_t *)malloc(r.content_len);
        if (!body) {
            send_err(fd, 500, "Internal Server Error", "内存不足");
            buf_free(&head);
            close(fd);
            return NULL;
        }
        size_t have = head.len - header_end;
        if (have > r.content_len) have = r.content_len;
        if (have) memcpy(body, head.data + header_end, have);
        body_len = have;
        while (body_len < r.content_len) {
            ssize_t n = read(fd, body + body_len, r.content_len - body_len);
            if (n <= 0) break;
            body_len += (size_t)n;
        }
    }
    buf_free(&head);

    if (str_eq(r.method, "OPTIONS") && !str_starts_with(r.path, "/api/fs/")) {
        send_raw(fd, 204, "No Content", "text/plain", NULL, 0, NULL);
    } else {
        route(fd, &r, body, body_len);
    }

    free(body);
    close(fd);
    return NULL;
}

static void *http_accept(void *arg) {
    (void)arg;
    while (!g_stop) {
        struct sockaddr_in addr;
        socklen_t alen = sizeof addr;
        int fd = accept(g_listen, (struct sockaddr *)&addr, &alen);
        if (fd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        struct timeval tv;
        tv.tv_sec = 15;
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

        hconn_t *c = (hconn_t *)calloc(1, sizeof *c);
        if (!c) {
            close(fd);
            continue;
        }
        c->fd = fd;
        pthread_t th;
        if (pthread_create(&th, NULL, http_conn, c) != 0) {
            close(fd);
            free(c);
            continue;
        }
        pthread_detach(th);
    }
    return NULL;
}

int http_server_start(const char *bind_addr, int port, const char *web_root) {
    if (g_started) return 0;
    if (web_root && *web_root) str_copy(g_webroot, sizeof g_webroot, web_root);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = (bind_addr && *bind_addr && !str_eq(bind_addr, "0.0.0.0"))
                               ? inet_addr(bind_addr)
                               : INADDR_ANY;
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        int e = -errno;
        close(fd);
        return e;
    }
    if (listen(fd, 64) != 0) {
        int e = -errno;
        close(fd);
        return e;
    }

    g_listen = fd;
    g_stop = 0;
    worker_pool_register_fd(fd);
    if (pthread_create(&g_accept, NULL, http_accept, NULL) != 0) {
        worker_pool_unregister_fd(fd);
        close(fd);
        g_listen = -1;
        return -1;
    }
    g_started = 1;
    LOGI("HTTP 服务已启动 %s:%d（静态目录 %s）", bind_addr ? bind_addr : "0.0.0.0", port, g_webroot);
    return 0;
}

void http_server_stop(void) {
    if (!g_started) return;
    g_stop = 1;
    if (g_listen >= 0) {
        shutdown(g_listen, SHUT_RDWR);
        close(g_listen);
        worker_pool_unregister_fd(g_listen);
        g_listen = -1;
    }
    pthread_join(g_accept, NULL);
    g_started = 0;
}
