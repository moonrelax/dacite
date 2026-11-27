/* libSceNet / libSceSsl / libSceHttp HLE.
 *
 * - libSceNet : sockets TCP/UDP réels de l'hôte (adresses BSD converties).
 * - libSceSsl : seulement l'init/term (le TLS est fait par libcurl).
 * - libSceHttp : requêtes HTTP/HTTPS exécutées par libcurl, chargée à
 *   l'exécution par dlopen("libcurl.so.4") ; ce n'est pas une dépendance de
 *   compilation. Sans libcurl, sceHttpInit réussit mais toute requête renvoie
 *   SCE_HTTP_ERROR_UNKNOWN avec un message clair dans le journal.
 *
 * Limites (documentées dans le README) : sceHttpSendRequest est synchrone et
 * met tout le corps de la réponse en mémoire avant sceHttpReadData ; pas de
 * mode non bloquant (sceHttpSetNonblock / epoll), pas de cookies, pas de
 * certificats client, pas de proxy. */
#include "hle.h"
#include "hle_int.h"
#include "log.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

/* ------------------------------------------------------------------ */
/* Codes d'erreur                                                      */
/* ------------------------------------------------------------------ */
#define HTTP_ERR_BEFORE_INIT    ((int)0x80431001)
#define HTTP_ERR_OUT_OF_MEMORY  ((int)0x80431022)
#define HTTP_ERR_INVALID_ID     ((int)0x80431100)
#define HTTP_ERR_INVALID_VALUE  ((int)0x804311fe)
#define HTTP_ERR_INVALID_URL    ((int)0x80433060)
#define HTTP_ERR_UNKNOWN_SCHEME ((int)0x80431061)
#define HTTP_ERR_NETWORK        ((int)0x80431063)
#define HTTP_ERR_BAD_RESPONSE   ((int)0x80431064)
#define HTTP_ERR_BEFORE_SEND    ((int)0x80431065)
#define HTTP_ERR_AFTER_SEND     ((int)0x80431066)
#define HTTP_ERR_TIMEOUT        ((int)0x80431068)
#define HTTP_ERR_UNKNOWN_METHOD ((int)0x8043106b)
#define HTTP_ERR_SSL            ((int)0x80431075)
#define HTTP_ERR_UNKNOWN        ((int)0x80431081)

#define NET_ERR(e) ((int)(0x80410100u | (unsigned)bsd_errno(e)))

/* Options sceHttpsEnableOption / DisableOption */
#define HTTPS_SERVER_VERIFY 0x01
#define HTTPS_CN_CHECK      0x04

/* ------------------------------------------------------------------ */
/* libcurl chargée dynamiquement (ABI publique stable de curl.h)       */
/* ------------------------------------------------------------------ */
enum {
    C_WRITEDATA = 10001, C_URL = 10002, C_ERRORBUFFER = 10010,
    C_POSTFIELDS = 10015, C_USERAGENT = 10018, C_HTTPHEADER = 10023,
    C_HEADERDATA = 10029, C_CUSTOMREQUEST = 10036, C_ACCEPT_ENCODING = 10102,
    C_WRITEFUNCTION = 20011, C_HEADERFUNCTION = 20079,
    C_POSTFIELDSIZE_LARGE = 30120,
    C_LOW_SPEED_LIMIT = 19, C_LOW_SPEED_TIME = 20, C_NOBODY = 44,
    C_POST = 47, C_FOLLOWLOCATION = 52, C_SSL_VERIFYPEER = 64,
    C_MAXREDIRS = 68, C_HTTPGET = 80, C_SSL_VERIFYHOST = 81,
    C_HTTP_VERSION = 84, C_NOSIGNAL = 99, C_CONNECTTIMEOUT_MS = 156,
};
#define CINFO_RESPONSE_CODE 0x200002
#define CURL_ERROR_SIZE 256

struct curl_slist;
static struct {
    int ok;
    int  (*global_init)(long);
    void *(*easy_init)(void);
    int  (*easy_setopt)(void *, int, ...);
    int  (*easy_perform)(void *);
    int  (*easy_getinfo)(void *, int, ...);
    void (*easy_cleanup)(void *);
    const char *(*easy_strerror)(int);
    struct curl_slist *(*slist_append)(struct curl_slist *, const char *);
    void (*slist_free_all)(struct curl_slist *);
} cu;
static pthread_once_t cu_once = PTHREAD_ONCE_INIT;

static void curl_load(void)
{
    void *h = dlopen("libcurl.so.4", RTLD_NOW | RTLD_LOCAL);
    if (!h) h = dlopen("libcurl.so", RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        LOG_ERR("réseau : libcurl introuvable (%s) — les requêtes HTTP(S) "
                "échoueront ; installez libcurl", dlerror());
        return;
    }
#define SYM(f, n) if (!(*(void **)&cu.f = dlsym(h, n))) goto bad;
    SYM(global_init, "curl_global_init")
    SYM(easy_init, "curl_easy_init")
    SYM(easy_setopt, "curl_easy_setopt")
    SYM(easy_perform, "curl_easy_perform")
    SYM(easy_getinfo, "curl_easy_getinfo")
    SYM(easy_cleanup, "curl_easy_cleanup")
    SYM(easy_strerror, "curl_easy_strerror")
    SYM(slist_append, "curl_slist_append")
    SYM(slist_free_all, "curl_slist_free_all")
#undef SYM
    if (cu.global_init(3 /* CURL_GLOBAL_ALL */) != 0) goto bad;
    cu.ok = 1;
    return;
bad:
    LOG_ERR("réseau : libcurl incomplète ou init échouée");
}

/* ------------------------------------------------------------------ */
/* Objets sceHttp : modèles, connexions et requêtes (un seul espace)   */
/* ------------------------------------------------------------------ */
enum { O_FREE, O_TMPL, O_CONN, O_REQ };
#define MAX_OBJ 256
#define MAX_HDR 32

typedef struct {
    char    *ua;
    int      http_ver;                /* 1 = 1.0, 2 = 1.1 */
    int      redirect;
    int      inflate;
    uint32_t https;
    uint32_t t_resolve, t_connect, t_send, t_recv;   /* µs, 0 = défaut */
    int      nhdr;
    char    *hdr[MAX_HDR];            /* "Nom: valeur" */
} settings;

typedef struct {
    int      kind;
    int      parent;
    settings s;
    char    *url;
    int      method;
    uint64_t content_len;
    /* réponse */
    int      sent;
    int      status;
    int      last_errno;
    char    *body;   size_t body_len, body_cap, rd;
    char    *head;   size_t head_len, head_cap;
} hobj;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static hobj g_obj[MAX_OBJ];
static int  g_http_inited;

static char *sdup(const char *s) { return s ? strdup(s) : NULL; }

static int settings_copy(settings *d, const settings *s)
{
    *d = *s;
    d->ua = sdup(s->ua);
    for (int i = 0; i < s->nhdr; i++) d->hdr[i] = strdup(s->hdr[i]);
    return 0;
}

static void settings_free(settings *s)
{
    free(s->ua);
    for (int i = 0; i < s->nhdr; i++) free(s->hdr[i]);
    memset(s, 0, sizeof *s);
}

static void obj_free(hobj *o)
{
    settings_free(&o->s);
    free(o->url); free(o->body); free(o->head);
    memset(o, 0, sizeof *o);
}

/* Appelant : g_lock tenu. Renvoie l'id (>= 1) ou une erreur. */
static int obj_new(int kind)
{
    for (int i = 0; i < MAX_OBJ; i++)
        if (g_obj[i].kind == O_FREE) {
            memset(&g_obj[i], 0, sizeof g_obj[i]);
            g_obj[i].kind = kind;
            return i + 1;
        }
    return HTTP_ERR_OUT_OF_MEMORY;
}

static hobj *obj_get(int id, int kind)    /* kind 0 = n'importe lequel */
{
    if (id < 1 || id > MAX_OBJ) return NULL;
    hobj *o = &g_obj[id - 1];
    if (o->kind == O_FREE || (kind && o->kind != kind)) return NULL;
    return o;
}

/* ------------------------------------------------------------------ */
/* libSceNet                                                           */
/* ------------------------------------------------------------------ */
static int g_pool_id;

static int sceNetInit(void) { return 0; }
static int sceNetTerm(void) { return 0; }

static int sceNetPoolCreate(const char *name, int size, int flags)
{
    (void)name; (void)size; (void)flags;
    return __atomic_add_fetch(&g_pool_id, 1, __ATOMIC_RELAXED);
}
static int sceNetPoolDestroy(int id) { (void)id; return 0; }

static int sceNetSocket(const char *name, int family, int type, int proto)
{
    (void)name;
    if (family != 2 /* AF_INET */) return NET_ERR(EAFNOSUPPORT);
    int t;
    switch (type) {
    case 1: t = SOCK_STREAM; break;
    case 2: t = SOCK_DGRAM;  break;
    default: return NET_ERR(EPROTONOSUPPORT);
    }
    int fd = socket(AF_INET, t | SOCK_CLOEXEC, proto);
    return fd < 0 ? NET_ERR(errno) : fd;
}

static int sceNetSocketClose(int s) { return close(s) < 0 ? NET_ERR(errno) : 0; }

/* SceNetSockaddrIn : disposition BSD {u8 len, u8 family, u16 port, u32 addr}. */
static int to_host_addr(const uint8_t *a, uint32_t len, struct sockaddr_in *o)
{
    if (!a || len < 8) return NET_ERR(EINVAL);
    if (a[1] != 2) return NET_ERR(EAFNOSUPPORT);
    memset(o, 0, sizeof *o);
    o->sin_family = AF_INET;
    memcpy(&o->sin_port, a + 2, 2);
    memcpy(&o->sin_addr, a + 4, 4);
    return 0;
}

static int sceNetConnect(int s, const void *addr, uint32_t len)
{
    struct sockaddr_in sa;
    int r = to_host_addr(addr, len, &sa);
    if (r) return r;
    return connect(s, (struct sockaddr *)&sa, sizeof sa) < 0 ? NET_ERR(errno) : 0;
}

static int sceNetSetsockopt(int s, int level, int opt, const void *val, uint32_t len)
{
    if (level == 6 /* IPPROTO_TCP */ && opt == 1 /* TCP_NODELAY */)
        return setsockopt(s, IPPROTO_TCP, TCP_NODELAY, val, len) < 0 ? NET_ERR(errno) : 0;
    if (level != 0xffff) return NET_ERR(ENOPROTOOPT);
    if (!val || len < 4) return NET_ERR(EINVAL);
    int v; memcpy(&v, val, 4);
    int o;
    switch (opt) {
    case 0x0004: o = SO_REUSEADDR; break;
    case 0x0008: o = SO_KEEPALIVE; break;
    case 0x0020: o = SO_BROADCAST; break;
    case 0x1001: o = SO_SNDBUF;    break;
    case 0x1002: o = SO_RCVBUF;    break;
    case 0x1005: case 0x1006: {    /* SO_SNDTIMEO / SO_RCVTIMEO : int en µs */
        struct timeval tv = { v / 1000000, v % 1000000 };
        o = opt == 0x1005 ? SO_SNDTIMEO : SO_RCVTIMEO;
        return setsockopt(s, SOL_SOCKET, o, &tv, sizeof tv) < 0 ? NET_ERR(errno) : 0;
    }
    case 0x1200: {                 /* SCE_NET_SO_NBIO */
        int fl = fcntl(s, F_GETFL);
        if (fl < 0) return NET_ERR(errno);
        fl = v ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
        return fcntl(s, F_SETFL, fl) < 0 ? NET_ERR(errno) : 0;
    }
    default: return NET_ERR(ENOPROTOOPT);
    }
    return setsockopt(s, SOL_SOCKET, o, &v, sizeof v) < 0 ? NET_ERR(errno) : 0;
}

static int map_msg_flags(int f)
{
    int r = MSG_NOSIGNAL;
    if (f & 0x80) r |= MSG_DONTWAIT;
    if (f & 0x02) r |= MSG_PEEK;
    if (f & 0x40) r |= MSG_WAITALL;
    return r;
}

static int64_t sceNetSend(int s, const void *buf, size_t len, int flags)
{
    ssize_t n = send(s, buf, len, map_msg_flags(flags));
    return n < 0 ? NET_ERR(errno) : n;
}

static int64_t sceNetRecv(int s, void *buf, size_t len, int flags)
{
    ssize_t n = recv(s, buf, len, map_msg_flags(flags) & ~MSG_NOSIGNAL);
    return n < 0 ? NET_ERR(errno) : n;
}

static uint16_t sceNetHtons(uint16_t v) { return __builtin_bswap16(v); }
static uint16_t sceNetNtohs(uint16_t v) { return __builtin_bswap16(v); }
static uint32_t sceNetHtonl(uint32_t v) { return __builtin_bswap32(v); }
static uint32_t sceNetNtohl(uint32_t v) { return __builtin_bswap32(v); }

/* ------------------------------------------------------------------ */
/* libSceSsl                                                           */
/* ------------------------------------------------------------------ */
static int sceSslInit(size_t pool) { (void)pool; return 1; }
static int sceSslTerm(int id) { (void)id; return 0; }

/* ------------------------------------------------------------------ */
/* libSceHttp                                                          */
/* ------------------------------------------------------------------ */
static int sceHttpInit(int net_id, int ssl_id, size_t pool)
{
    (void)net_id; (void)ssl_id; (void)pool;
    pthread_once(&cu_once, curl_load);
    __atomic_store_n(&g_http_inited, 1, __ATOMIC_RELEASE);
    return 1;
}

static int sceHttpTerm(int ctx)
{
    (void)ctx;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_OBJ; i++) if (g_obj[i].kind) obj_free(&g_obj[i]);
    g_http_inited = 0;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int sceHttpCreateTemplate(int ctx, const char *ua, int ver, int auto_proxy)
{
    (void)ctx; (void)auto_proxy;
    if (!__atomic_load_n(&g_http_inited, __ATOMIC_ACQUIRE)) return HTTP_ERR_BEFORE_INIT;
    pthread_mutex_lock(&g_lock);
    int id = obj_new(O_TMPL);
    if (id > 0) {
        hobj *o = obj_get(id, O_TMPL);
        o->s.ua = sdup(ua);
        o->s.http_ver = ver == 1 ? 1 : 2;
        o->s.redirect = 1;
        o->s.https = HTTPS_SERVER_VERIFY | HTTPS_CN_CHECK;
    }
    pthread_mutex_unlock(&g_lock);
    return id;
}

/* Crée un enfant (connexion ou requête) qui hérite des réglages du parent. */
static int child_new(int parent, int pkind, int kind, const char *url)
{
    if (!url || !*url) return HTTP_ERR_INVALID_URL;
    if (strncasecmp(url, "http://", 7) && strncasecmp(url, "https://", 8))
        return HTTP_ERR_UNKNOWN_SCHEME;
    pthread_mutex_lock(&g_lock);
    int id;
    hobj *p = obj_get(parent, pkind);
    if (!p) id = HTTP_ERR_INVALID_ID;
    else if ((id = obj_new(kind)) > 0) {
        p = obj_get(parent, pkind);
        hobj *o = obj_get(id, kind);
        o->parent = parent;
        settings_copy(&o->s, &p->s);
        o->url = strdup(url);
    }
    pthread_mutex_unlock(&g_lock);
    return id;
}

static int sceHttpCreateConnectionWithURL(int tmpl, const char *url, int keepalive)
{
    (void)keepalive;
    return child_new(tmpl, O_TMPL, O_CONN, url);
}

static int sceHttpCreateRequestWithURL(int conn, int method, const char *url, uint64_t clen)
{
    if (method < 0 || method > 7) return HTTP_ERR_UNKNOWN_METHOD;
    int id = child_new(conn, O_CONN, O_REQ, url);
    if (id > 0) {
        pthread_mutex_lock(&g_lock);
        hobj *o = obj_get(id, O_REQ);
        o->method = method;
        o->content_len = clen;
        pthread_mutex_unlock(&g_lock);
    }
    return id;
}

static int sceHttpCreateRequestWithURL2(int conn, const char *method, const char *url, uint64_t clen)
{
    static const char *const names[] =
        { "GET", "POST", "HEAD", "OPTIONS", "PUT", "DELETE", "TRACE", "CONNECT" };
    if (!method) return HTTP_ERR_UNKNOWN_METHOD;
    for (int i = 0; i < 8; i++)
        if (!strcasecmp(method, names[i]))
            return sceHttpCreateRequestWithURL(conn, i, url, clen);
    return HTTP_ERR_UNKNOWN_METHOD;
}

static int delete_obj(int id, int kind)
{
    pthread_mutex_lock(&g_lock);
    hobj *o = obj_get(id, kind);
    int r = o ? 0 : HTTP_ERR_INVALID_ID;
    if (o) obj_free(o);
    pthread_mutex_unlock(&g_lock);
    return r;
}
static int sceHttpDeleteTemplate(int id)   { return delete_obj(id, O_TMPL); }
static int sceHttpDeleteConnection(int id) { return delete_obj(id, O_CONN); }
static int sceHttpDeleteRequest(int id)    { return delete_obj(id, O_REQ); }

/* Modification d'un réglage sur un modèle, une connexion ou une requête. */
#define SETTER(name, field, T)                                       \
    static int name(int id, T v)                                     \
    {                                                                \
        pthread_mutex_lock(&g_lock);                                 \
        hobj *o = obj_get(id, 0);                                    \
        if (o) o->s.field = v;                                       \
        pthread_mutex_unlock(&g_lock);                               \
        return o ? 0 : HTTP_ERR_INVALID_ID;                          \
    }
SETTER(sceHttpSetAutoRedirect,      redirect,  int)
SETTER(sceHttpSetInflateGZIPEnabled, inflate,  int)
SETTER(sceHttpSetResolveTimeOut,    t_resolve, uint32_t)
SETTER(sceHttpSetConnectTimeOut,    t_connect, uint32_t)
SETTER(sceHttpSetSendTimeOut,       t_send,    uint32_t)
SETTER(sceHttpSetRecvTimeOut,       t_recv,    uint32_t)
#undef SETTER

static int https_flags(int id, uint32_t f, int on)
{
    pthread_mutex_lock(&g_lock);
    hobj *o = obj_get(id, 0);
    if (o) o->s.https = on ? (o->s.https | f) : (o->s.https & ~f);
    pthread_mutex_unlock(&g_lock);
    return o ? 0 : HTTP_ERR_INVALID_ID;
}
static int sceHttpsEnableOption(int id, uint32_t f)  { return https_flags(id, f, 1); }
static int sceHttpsDisableOption(int id, uint32_t f) { return https_flags(id, f, 0); }

static int sceHttpSetRequestContentLength(int id, uint64_t len)
{
    pthread_mutex_lock(&g_lock);
    hobj *o = obj_get(id, O_REQ);
    if (o) o->content_len = len;
    pthread_mutex_unlock(&g_lock);
    return o ? 0 : HTTP_ERR_INVALID_ID;
}

static int sceHttpAddRequestHeader(int id, const char *name, const char *val, uint32_t mode)
{
    if (!name || !*name || !val || mode > 1) return HTTP_ERR_INVALID_VALUE;
    size_t nl = strlen(name);
    char *line = malloc(nl + strlen(val) + 3);
    if (!line) return HTTP_ERR_OUT_OF_MEMORY;
    strcpy(line, name); strcat(line, ": "); strcat(line, val);
    int r = 0;
    pthread_mutex_lock(&g_lock);
    hobj *o = obj_get(id, 0);
    if (!o) r = HTTP_ERR_INVALID_ID;
    else {
        int i = o->s.nhdr;
        if (mode == 0)          /* écrase un en-tête existant du même nom */
            for (i = 0; i < o->s.nhdr; i++)
                if (!strncasecmp(o->s.hdr[i], name, nl) && o->s.hdr[i][nl] == ':') break;
        if (i < o->s.nhdr) { free(o->s.hdr[i]); o->s.hdr[i] = line; line = NULL; }
        else if (o->s.nhdr < MAX_HDR) { o->s.hdr[o->s.nhdr++] = line; line = NULL; }
        else r = HTTP_ERR_OUT_OF_MEMORY;
    }
    pthread_mutex_unlock(&g_lock);
    free(line);
    return r;
}

static int sceHttpRemoveRequestHeader(int id, const char *name)
{
    if (!name) return HTTP_ERR_INVALID_VALUE;
    size_t nl = strlen(name);
    pthread_mutex_lock(&g_lock);
    hobj *o = obj_get(id, 0);
    if (o)
        for (int i = 0; i < o->s.nhdr; i++)
            if (!strncasecmp(o->s.hdr[i], name, nl) && o->s.hdr[i][nl] == ':') {
                free(o->s.hdr[i]);
                o->s.hdr[i--] = o->s.hdr[--o->s.nhdr];
            }
    pthread_mutex_unlock(&g_lock);
    return o ? 0 : HTTP_ERR_INVALID_ID;
}

/* Tampons de réponse (remplis par les rappels curl, hors verrou). */
static int buf_add(char **b, size_t *len, size_t *cap, const char *d, size_t n)
{
    if (*len + n + 1 > *cap) {
        size_t nc = *cap ? *cap : 4096;
        while (nc < *len + n + 1) nc *= 2;
        char *p = realloc(*b, nc);
        if (!p) return -1;
        *b = p; *cap = nc;
    }
    memcpy(*b + *len, d, n);
    *len += n;
    (*b)[*len] = 0;
    return 0;
}

static size_t on_body(char *d, size_t sz, size_t nm, void *u)
{
    hobj *o = u;
    return buf_add(&o->body, &o->body_len, &o->body_cap, d, sz * nm) ? 0 : sz * nm;
}

static size_t on_head(char *d, size_t sz, size_t nm, void *u)
{
    hobj *o = u;
    size_t n = sz * nm;
    if (n >= 5 && !memcmp(d, "HTTP/", 5)) o->head_len = 0;  /* nouvelle réponse (redirection) */
    if (o->head_len == 0 && n >= 5 && memcmp(d, "HTTP/", 5)) return n;
    return buf_add(&o->head, &o->head_len, &o->head_cap, d, n) ? 0 : n;
}

static int map_curl(int c)
{
    switch (c) {
    case 0:  return 0;
    case 1:  return HTTP_ERR_UNKNOWN_SCHEME;  /* UNSUPPORTED_PROTOCOL */
    case 3:  return HTTP_ERR_INVALID_URL;     /* URL_MALFORMAT */
    case 5: case 6: case 7: case 55: case 56: return HTTP_ERR_NETWORK;
    case 8: case 52: case 47: return HTTP_ERR_BAD_RESPONSE;
    case 28: return HTTP_ERR_TIMEOUT;
    case 35: case 58: case 60: return HTTP_ERR_SSL;
    case 42: return (int)0x80431080;          /* ABORTED */
    default: return HTTP_ERR_UNKNOWN;
    }
}

static int sceHttpSendRequest(int id, const void *post, size_t size)
{
    pthread_mutex_lock(&g_lock);
    hobj *o = obj_get(id, O_REQ);
    if (!o) { pthread_mutex_unlock(&g_lock); return HTTP_ERR_INVALID_ID; }
    if (o->sent) { pthread_mutex_unlock(&g_lock); return HTTP_ERR_AFTER_SEND; }
    o->sent = 1;
    pthread_mutex_unlock(&g_lock);
    /* L'objet reste valide tant que le jeu ne le détruit pas pendant l'envoi. */

    if (!cu.ok) {
        LOG_ERR("sceHttpSendRequest %s : libcurl absente, requête impossible", o->url);
        o->last_errno = 2;
        return HTTP_ERR_UNKNOWN;
    }
    void *c = cu.easy_init();
    if (!c) return HTTP_ERR_OUT_OF_MEMORY;
    static const char *const meth[] =
        { "GET", "POST", "HEAD", "OPTIONS", "PUT", "DELETE", "TRACE", "CONNECT" };
    char err[CURL_ERROR_SIZE] = "";
    struct curl_slist *hl = NULL;
    for (int i = 0; i < o->s.nhdr; i++) hl = cu.slist_append(hl, o->s.hdr[i]);

    cu.easy_setopt(c, C_URL, o->url);
    cu.easy_setopt(c, C_ERRORBUFFER, err);
    cu.easy_setopt(c, C_NOSIGNAL, 1L);
    cu.easy_setopt(c, C_WRITEFUNCTION, on_body);
    cu.easy_setopt(c, C_WRITEDATA, o);
    cu.easy_setopt(c, C_HEADERFUNCTION, on_head);
    cu.easy_setopt(c, C_HEADERDATA, o);
    cu.easy_setopt(c, C_HTTP_VERSION, (long)(o->s.http_ver == 1 ? 1 : 2));
    if (o->s.ua) cu.easy_setopt(c, C_USERAGENT, o->s.ua);
    if (hl) cu.easy_setopt(c, C_HTTPHEADER, hl);
    cu.easy_setopt(c, C_FOLLOWLOCATION, (long)(o->s.redirect != 0));
    cu.easy_setopt(c, C_MAXREDIRS, 10L);
    if (o->s.inflate) cu.easy_setopt(c, C_ACCEPT_ENCODING, "");
    cu.easy_setopt(c, C_SSL_VERIFYPEER, (long)!!(o->s.https & HTTPS_SERVER_VERIFY));
    cu.easy_setopt(c, C_SSL_VERIFYHOST, (o->s.https & HTTPS_CN_CHECK) ? 2L : 0L);
    uint64_t ct = (uint64_t)o->s.t_resolve + o->s.t_connect;
    if (ct) cu.easy_setopt(c, C_CONNECTTIMEOUT_MS, (long)(ct / 1000 ? ct / 1000 : 1));
    if (o->s.t_recv) {          /* délai de réception : abandon si < 1 o/s */
        cu.easy_setopt(c, C_LOW_SPEED_LIMIT, 1L);
        cu.easy_setopt(c, C_LOW_SPEED_TIME, (long)(o->s.t_recv / 1000000 ? o->s.t_recv / 1000000 : 1));
    }
    switch (o->method) {
    case 0: cu.easy_setopt(c, C_HTTPGET, 1L); break;
    case 2: cu.easy_setopt(c, C_NOBODY, 1L); break;
    default:
        if (o->method == 1) cu.easy_setopt(c, C_POST, 1L);
        else cu.easy_setopt(c, C_CUSTOMREQUEST, meth[o->method]);
        if (post || size) {
            cu.easy_setopt(c, C_POSTFIELDS, post ? post : "");
            cu.easy_setopt(c, C_POSTFIELDSIZE_LARGE, (int64_t)size);
        }
        break;
    }

    int cr = cu.easy_perform(c);
    long code = 0;
    cu.easy_getinfo(c, CINFO_RESPONSE_CODE, &code);
    cu.easy_cleanup(c);
    if (hl) cu.slist_free_all(hl);

    o->status = (int)code;
    o->last_errno = cr;
    if (cr) {
        LOG_ERR("sceHttpSendRequest %s %s : curl %d (%s)", meth[o->method], o->url,
                cr, err[0] ? err : cu.easy_strerror(cr));
        return map_curl(cr);
    }
    LOG_INFO("http %s %s -> %ld (%zu octets)", meth[o->method], o->url, code, o->body_len);
    return 0;
}

static int sceHttpGetStatusCode(int id, int *code)
{
    hobj *o = obj_get(id, O_REQ);
    if (!o) return HTTP_ERR_INVALID_ID;
    if (!code) return HTTP_ERR_INVALID_VALUE;
    if (!o->status) return HTTP_ERR_BEFORE_SEND;
    *code = o->status;
    return 0;
}

static int sceHttpGetAllResponseHeaders(int id, char **hdr, size_t *size)
{
    hobj *o = obj_get(id, O_REQ);
    if (!o) return HTTP_ERR_INVALID_ID;
    if (!hdr || !size) return HTTP_ERR_INVALID_VALUE;
    if (!o->status) return HTTP_ERR_BEFORE_SEND;
    if (!o->head && buf_add(&o->head, &o->head_len, &o->head_cap, "", 0))
        return HTTP_ERR_OUT_OF_MEMORY;
    *hdr = o->head;
    *size = o->head_len;
    return 0;
}

/* result : 0 = longueur connue, 1 = absente, 2 = transfert chunked. */
static int sceHttpGetResponseContentLength(int id, int *result, uint64_t *len)
{
    hobj *o = obj_get(id, O_REQ);
    if (!o) return HTTP_ERR_INVALID_ID;
    if (!result || !len) return HTTP_ERR_INVALID_VALUE;
    if (!o->status) return HTTP_ERR_BEFORE_SEND;
    *len = 0;
    *result = 1;
    int encoded = 0;
    for (char *l = o->head; l && *l; ) {
        char *e = strchr(l, '\n');
        if (!strncasecmp(l, "Content-Length:", 15)) { *len = strtoull(l + 15, NULL, 10); *result = 0; }
        else if (!strncasecmp(l, "Transfer-Encoding:", 18) && strcasestr(l, "chunked") &&
                 (!e || strcasestr(l, "chunked") < e)) *result = 2;
        else if (!strncasecmp(l, "Content-Encoding:", 17)) encoded = 1;
        l = e ? e + 1 : NULL;
    }
    /* Corps décompressé par curl : la longueur réelle est celle du tampon. */
    if (o->s.inflate && encoded && o->method != 2) { *len = o->body_len; *result = 0; }
    else if (*result == 2 && o->method != 2) { *len = o->body_len; *result = 0; }
    return 0;
}

static int64_t sceHttpReadData(int id, void *buf, size_t size)
{
    hobj *o = obj_get(id, O_REQ);
    if (!o) return HTTP_ERR_INVALID_ID;
    if (!o->status) return HTTP_ERR_BEFORE_SEND;
    if (!buf && size) return HTTP_ERR_INVALID_VALUE;
    size_t n = o->body_len - o->rd;
    if (n > size) n = size;
    if (n) memcpy(buf, o->body + o->rd, n);
    o->rd += n;
    return (int64_t)n;
}

static int sceHttpGetLastErrno(int id, int *e)
{
    hobj *o = obj_get(id, 0);
    if (!o) return HTTP_ERR_INVALID_ID;
    if (e) *e = o->last_errno;
    return 0;
}

/* libSceHttp2 / libSceNpWebApi2 : seules l'init et la fin des contextes de
 * bibliothèque sont gérées (sur console elles ne font qu'allouer un pool et
 * réussissent même hors ligne). Aucune requête HTTP/2 ni WebApi PSN n'est
 * implémentée : ces appels restent des imports inconnus journalisés. */
#define LIBCTX_MAX 32
static int g_h2_ctx[LIBCTX_MAX], g_h2_tmpl[LIBCTX_MAX], g_h2_req[LIBCTX_MAX], g_wa2_ctx[LIBCTX_MAX];

static int libctx_new(int *tab)
{
    pthread_mutex_lock(&g_lock);
    int id = HTTP_ERR_OUT_OF_MEMORY;
    for (int i = 0; i < LIBCTX_MAX; i++)
        if (!tab[i]) { tab[i] = 1; id = i + 1; break; }
    pthread_mutex_unlock(&g_lock);
    return id;
}
static int libctx_valid(const int *tab, int id)
{
    return id >= 1 && id <= LIBCTX_MAX && __atomic_load_n(&tab[id - 1], __ATOMIC_ACQUIRE);
}
static int libctx_free(int *tab, int id)
{
    pthread_mutex_lock(&g_lock);
    int ok = id >= 1 && id <= LIBCTX_MAX && tab[id - 1];
    if (ok) tab[id - 1] = 0;
    pthread_mutex_unlock(&g_lock);
    return ok ? 0 : HTTP_ERR_INVALID_ID;
}

static int sceHttp2Init(int net, int ssl, size_t pool, int max)
{
    (void)net; (void)ssl;
    if (!pool || max <= 0) return HTTP_ERR_INVALID_VALUE;
    int id = libctx_new(g_h2_ctx);
    LOG_INFO("sceHttp2Init(pool=%zu, max=%d) -> %d (requêtes HTTP/2 non implémentées)",
             pool, max, id);
    return id;
}
static int sceHttp2Term(int id) { return libctx_free(g_h2_ctx, id); }
static int sceHttp2CreateTemplate(int ctx, const char *ua, int ver, int auto_proxy)
{
    (void)ver; (void)auto_proxy;
    if (!libctx_valid(g_h2_ctx, ctx)) return (int)0x817B1100;
    if (!ua || !*ua) return (int)0x817B11FE;
    return libctx_new(g_h2_tmpl);
}
static int sceHttp2DeleteTemplate(int id) { return libctx_free(g_h2_tmpl, id); }
static int sceHttp2CreateRequestWithURL(int tmpl, const char *method, const char *url, uint64_t len)
{
    (void)len;
    if (!libctx_valid(g_h2_tmpl, tmpl)) return (int)0x817B1100;
    if (!method || !*method || !url || !*url) return (int)0x817B11FE;
    return libctx_new(g_h2_req);
}
static int sceHttp2DeleteRequest(int id) { return libctx_free(g_h2_req, id); }
static int h2_ok(void) { return 0; }
static int h2_prohibited(void) { return (int)0x817B5224; }

typedef struct {
    int      is_opaque;
    int      pad0;
    char    *scheme, *username, *password, *hostname, *path, *query, *fragment;
    uint16_t port;
    uint8_t  pad1[14];
} http_uri_t;

static char *uri_put(char **cur, const char *s, size_t n)
{
    char *p = *cur;
    memcpy(p, s, n);
    p[n] = '\0';
    *cur += n + 1;
    return p;
}

static int sceHttpUriParse(http_uri_t *out, const char *src, char *pool, size_t *req_sz, size_t pool_sz)
{
    if (!src) return HTTP_ERR_INVALID_URL;
    if (!out && !pool && !req_sz) return HTTP_ERR_INVALID_VALUE;

    const char *p = src, *colon = strchr(p, ':');
    if (!colon || colon == p) return HTTP_ERR_INVALID_URL;
    const char *sch = p;
    size_t sch_n = (size_t)(colon - p);
    p = colon + 1;

    int opaque = (p[0] != '/' || p[1] != '/');
    const char *usr = NULL, *pwd = NULL, *hst = NULL, *pth = NULL, *qry = NULL, *frg = NULL;
    size_t usr_n = 0, pwd_n = 0, hst_n = 0, pth_n = 0, qry_n = 0, frg_n = 0;
    uint16_t port = 0;

    const char *hash = strchr(p, '#');
    const char *end = hash ? hash : p + strlen(p);
    if (hash) { frg = hash + 1; frg_n = strlen(frg); }
    const char *q = memchr(p, '?', (size_t)(end - p));
    if (q) { qry = q + 1; qry_n = (size_t)(end - qry); end = q; }

    if (opaque) {
        pth = p;
        pth_n = (size_t)(end - p);
    } else {
        p += 2;
        const char *slash = memchr(p, '/', (size_t)(end - p));
        const char *auth_end = slash ? slash : end;
        if (slash) { pth = slash; pth_n = (size_t)(end - slash); }
        const char *at = memchr(p, '@', (size_t)(auth_end - p));
        if (at) {
            const char *uc = memchr(p, ':', (size_t)(at - p));
            usr = p;
            if (uc) { usr_n = (size_t)(uc - p); pwd = uc + 1; pwd_n = (size_t)(at - pwd); }
            else usr_n = (size_t)(at - p);
            p = at + 1;
        }
        const char *pc = (p < auth_end && *p == '[') ? memchr(p, ']', (size_t)(auth_end - p)) : NULL;
        const char *hc = memchr(pc ? pc : p, ':', (size_t)(auth_end - (pc ? pc : p)));
        hst = p;
        if (hc) {
            hst_n = (size_t)(hc - p);
            unsigned long v = strtoul(hc + 1, NULL, 10);
            if (v > 65535) return HTTP_ERR_INVALID_URL;
            port = (uint16_t)v;
        } else {
            hst_n = (size_t)(auth_end - p);
        }
        if (!port && sch_n == 4 && !strncasecmp(sch, "http", 4)) port = 80;
        else if (!port && sch_n == 5 && !strncasecmp(sch, "https", 5)) port = 443;
    }

    size_t need = sch_n + 1 + (usr ? usr_n + 1 : 0) + (pwd ? pwd_n + 1 : 0) +
                  (hst ? hst_n + 1 : 0) + (pth ? pth_n + 1 : 0) +
                  (qry ? qry_n + 1 : 0) + (frg ? frg_n + 1 : 0);
    if (req_sz) *req_sz = need;
    if (out && pool) {
        if (pool_sz < need) return HTTP_ERR_OUT_OF_MEMORY;
        memset(out, 0, sizeof *out);
        out->is_opaque = opaque;
        out->port = port;
        char *cur = pool;
        out->scheme = uri_put(&cur, sch, sch_n);
        if (usr) out->username = uri_put(&cur, usr, usr_n);
        if (pwd) out->password = uri_put(&cur, pwd, pwd_n);
        if (hst) out->hostname = uri_put(&cur, hst, hst_n);
        if (pth) out->path     = uri_put(&cur, pth, pth_n);
        if (qry) out->query    = uri_put(&cur, qry, qry_n);
        if (frg) out->fragment = uri_put(&cur, frg, frg_n);
    }
    return 0;
}

static int sceNpWebApi2Initialize(int http2, size_t pool)
{
    if (!libctx_valid(g_h2_ctx, http2)) return HTTP_ERR_INVALID_ID;
    if (!pool) return HTTP_ERR_INVALID_VALUE;
    int id = libctx_new(g_wa2_ctx);
    LOG_INFO("sceNpWebApi2Initialize(http2=%d, pool=%zu) -> %d (pas de PSN)", http2, pool, id);
    return id;
}
static int sceNpWebApi2Terminate(int id) { return libctx_free(g_wa2_ctx, id); }
static int npwa2_enosys(void) { return SCE_KERNEL_ERR(ENOSYS); }

const hle_sym hle_net_syms[] = {
    HLE(sceHttp2Init), HLE(sceHttp2Term),
    HLE_AS("#+wCt7fCijgk", sceHttp2CreateTemplate), HLE(sceHttp2DeleteTemplate),
    HLE(sceHttp2CreateRequestWithURL), HLE(sceHttp2DeleteRequest),
    HLE_AS("#BJgi0CH7al4", h2_ok), HLE_AS("#-HIO4VT87v8", h2_ok),
    HLE_AS("#YrWX+DhPHQY", h2_ok), HLE_AS("#B37SruheQ5Y", h2_ok),
    HLE_AS("#EWcwMpbr5F8", h2_ok), HLE_AS("#izvHhqgDt44", h2_ok),
    HLE_AS("#XPtW45xiLHk", h2_ok), HLE_AS("#ACjtE27aErY", h2_ok),
    HLE_AS("#jjFahkBPCYs", h2_ok), HLE_AS("#b9AvoIaOuHI", h2_ok),
    HLE_AS("#nrPfOE8TQu0", h2_ok), HLE_AS("#FSAFOzi0FpM", h2_ok),
    HLE_AS("#A+NVAFu4eCg", h2_prohibited), HLE_AS("sceHttp2SendRequest", h2_prohibited),
    HLE(sceNpWebApi2Initialize), HLE(sceNpWebApi2Terminate), HLE_AS("#3EI-OSJ65Xc", npwa2_enosys),
    HLE_AS("#IWalAn-guFs", sceHttpUriParse),
    HLE(sceNetInit), HLE(sceNetTerm),
    HLE(sceNetPoolCreate), HLE(sceNetPoolDestroy),
    HLE(sceNetSocket), HLE(sceNetSocketClose), HLE(sceNetConnect),
    HLE(sceNetSetsockopt), HLE(sceNetSend), HLE(sceNetRecv),
    HLE(sceNetHtons), HLE(sceNetNtohs), HLE(sceNetHtonl), HLE(sceNetNtohl),
    HLE(sceSslInit), HLE(sceSslTerm),
    HLE(sceHttpInit), HLE(sceHttpTerm),
    HLE(sceHttpCreateTemplate), HLE(sceHttpDeleteTemplate),
    HLE(sceHttpCreateConnectionWithURL), HLE(sceHttpDeleteConnection),
    HLE(sceHttpCreateRequestWithURL), HLE(sceHttpCreateRequestWithURL2),
    HLE(sceHttpDeleteRequest),
    HLE(sceHttpSetAutoRedirect), HLE(sceHttpSetInflateGZIPEnabled),
    HLE(sceHttpSetResolveTimeOut), HLE(sceHttpSetConnectTimeOut),
    HLE(sceHttpSetSendTimeOut), HLE(sceHttpSetRecvTimeOut),
    HLE(sceHttpsEnableOption), HLE(sceHttpsDisableOption),
    HLE(sceHttpSetRequestContentLength),
    HLE(sceHttpAddRequestHeader), HLE(sceHttpRemoveRequestHeader),
    HLE(sceHttpSendRequest), HLE(sceHttpGetStatusCode),
    HLE(sceHttpGetAllResponseHeaders), HLE(sceHttpGetResponseContentLength),
    HLE(sceHttpReadData), HLE(sceHttpGetLastErrno),
};
const size_t hle_net_count = sizeof hle_net_syms / sizeof *hle_net_syms;
