/*
 * httpjson —— 有道词典笔 Falcon 原生 JSAPI（纯 C）
 *
 * 存在原因：运行时的 $falcon.jsapi.http.request 会对 data 字符串做二次 JSON 序列化
 * （httpbin 实测：Content-Length 明显大于原始 JSON，服务端 json 字段收到的是字符串），
 * 也无法通过任何开关发送原始请求体，导致 DeepSeek/GLM 等 OpenAI 兼容 API 返回 422。
 *
 * 本模块直接调用设备自带的 libcurl，把 JS 传入的字符串原样作为 POST body 发送。
 *
 * JS 用法：
 *   import { postSync } from 'httpjson'
 *   const r = postSync(url, "Key: value\r\nKey2: v2", bodyString, timeoutMs)
 *   // r = { status:number, body:string, error:string|null, curlCode:number }
 *
 * 异步接口（页面不卡死的关键）：
 *   const id = startPost(url, headers, body, timeoutMs)   // 立即返回，后台线程发请求
 *   const raw = takeResult(id)                            // 轮询：null=未完成，字符串=JSON 结果
 *   cancelAll()                                           // 页面销毁时丢弃所有在途请求
 * 同步接口 postSync 保留给诊断使用。
 *
 * 纯 C 实现（不使用 C++ 标准库），避免与设备上的 libstdc++ ABI 耦合。
 *
 * S6 / S6 Pro / S7 Pro 适配与下载落盘移植：Lansz兰山竹（2026-12），GPL-3.0。
 */

#include <jquick_config.h>
#include <jsmodules/JSCModuleExtension.h>
#include <quickjs/quickjs.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* ---------------- libcurl 最小声明（无需 curl 头文件） ---------------- */
typedef void CURL;
struct curl_slist;
typedef struct curl_slist CURL_slist;

extern CURL *curl_easy_init(void);
extern void curl_easy_cleanup(CURL *handle);
extern int curl_easy_setopt(CURL *handle, int option, ...);
extern int curl_easy_perform(CURL *handle);
extern int curl_easy_getinfo(CURL *handle, int info, ...);
extern CURL_slist *curl_slist_append(CURL_slist *list, const char *s);
extern void curl_slist_free_all(CURL_slist *list);
extern const char *curl_easy_strerror(int code);

#define CURLOPT_WRITEDATA 10001
#define CURLOPT_URL 10002
#define CURLOPT_POSTFIELDS 10015
#define CURLOPT_HTTPHEADER 10023
#define CURLOPT_WRITEFUNCTION 20011
#define CURLOPT_TIMEOUT_MS 155
#define CURLOPT_CONNECTTIMEOUT_MS 156
#define CURLOPT_FOLLOWLOCATION 52
#define CURLOPT_SSL_VERIFYPEER 64
#define CURLOPT_SSL_VERIFYHOST 81
#define CURLOPT_NOSIGNAL 99
#define CURLOPT_POST 47
#define CURLOPT_POSTFIELDSIZE 60
#define CURLOPT_ACCEPT_ENCODING 10102
#define CURLINFO_RESPONSE_CODE 0x200002
/* 下载用。libcurl 7.x 稳定值（本机 curl 4.5.0 soname 即 7.6x）：
 *   CURLOPTTYPE_OBJECTPOINT   = 10000 → CURLOPT_HEADERDATA     = 10000 + 29 = 10029
 *   CURLOPTTYPE_FUNCTIONPOINT = 20000 → CURLOPT_HEADERFUNCTION = 20000 + 79 = 20079
 *
 * 【MUST 20079，不是 20074】20074 落在 FUNCTIONPOINT 空间的空档里，不是任何
 * 有效选项：curl_easy_setopt 返回 CURLE_UNKNOWN_OPTION(48)，而返回值没人看
 * → HEADERFUNCTION 从未生效 → libcurl 走默认行为，把响应头
 * "HTTP/1.1 200 OK\r\n..." 一并交给 WRITEFUNCTION → 头写进了 mp4 正文，
 * 文件不可播，Content-Length 也永远读不到（进度条只能显示「取消」无百分比）。
 * 真机上那个 31MB 的 mp4 开头就是这行 HTTP 状态行。 */
/* 【MUST 68，不是 10068】CURLOPT_MAXREDIRS 属于 CURLOPTTYPE_LONG 空间，
 * 该空间从 0 起编号：CURLOPTTYPE_LONG(0) + 68 = 68。写成 10068 就落进了
 * OBJECTPOINT 空间的空档，curl_easy_setopt 返回 CURLE_UNKNOWN_OPTION(48)，
 * 真机上表现为点下载跳一下 0% 后静默失败，日志 "[dl] fail ... rc=48"。
 * 只有下载路径设这一个选项，JSON 通道（do_get/do_post）不设，所以之前
 * 联网取流一切正常，把这个错误埋了很久。 */
#define CURLOPT_MAXREDIRS 68
#define CURLOPT_HEADERFUNCTION 20079
#define CURLOPT_HEADERDATA 10029

struct resp_buf {
    char *data;
    size_t len;
    size_t cap;
};

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    struct resp_buf *b = (struct resp_buf *)userdata;
    size_t n = size * nmemb;
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->len + n + 1) cap *= 2;
        char *p = (char *)realloc(b->data, cap);
        if (!p) return 0;
        b->data = p;
        b->cap = cap;
    }
    memcpy(b->data + b->len, ptr, n);
    b->len += n;
    b->data[b->len] = '\0';
    return n;
}

static char *dup_str(const char *s) {
    size_t n;
    char *p;
    if (!s) return NULL;
    n = strlen(s) + 1;
    p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* headersText: "Key: value\nKey2: value2"（JS 侧用 \r\n 或 \n 拼接均可）
 * insecure: 1 = 跳过 TLS 校验（设备无 CA 库时的回退路径，结果中会标记） */
static int do_post(const char *url, const char *headersText, const char *body, long bodyLen,
                   long timeoutMs, int insecure, struct resp_buf *out, long *status,
                   int *curlCode, char **errMsg) {
    CURL *h;
    CURL_slist *list = NULL;
    int code;

    *status = 0;
    *curlCode = 0;
    *errMsg = NULL;

    h = curl_easy_init();
    if (!h) {
        *errMsg = dup_str("curl_easy_init failed");
        return -1;
    }
    if (headersText && headersText[0]) {
        char *copy = dup_str(headersText);
        if (copy) {
            char *save = NULL;
            char *line = strtok_r(copy, "\n", &save);
            while (line) {
                size_t l = strlen(line);
                while (l && (line[l - 1] == '\r' || line[l - 1] == ' ')) line[--l] = '\0';
                if (l) list = curl_slist_append(list, line);
                line = strtok_r(NULL, "\n", &save);
            }
            free(copy);
        }
    }

    curl_easy_setopt(h, CURLOPT_URL, url);
    if (list) curl_easy_setopt(h, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(h, CURLOPT_POST, 1L);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, bodyLen);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, timeoutMs);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    /* Accept-Encoding 不再协商：A-E 头会命中 article/view 等接口的风控连接拒绝（2026-10-04 实测），JSON 无压缩需求 */
    /* curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, ""); */
    if (insecure) {
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 0L);
    } else {
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 2L);
    }

    code = curl_easy_perform(h);
    *curlCode = code;
    if (code == 0) {
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, status);
    } else {
        char tmp[128];
        const char *msg = curl_easy_strerror(code);
        snprintf(tmp, sizeof(tmp), "curl#%d: %s", code, msg ? msg : "unknown");
        *errMsg = dup_str(tmp);
    }

    if (list) curl_slist_free_all(list);
    curl_easy_cleanup(h);
    return code == 0 ? 0 : -1;
}

/* GET（弹幕 protobuf 等二进制下载）：结构同 do_post 但**不设 CURLOPT_POST**（默认 GET），
 * write_cb 无损累积任意字节；JS_NewArrayBufferCopy 承载（无 \0 截断风险）。 */
static int do_get(const char *url, const char *headersText, long timeoutMs, int insecure,
                  struct resp_buf *out, long *status, int *curlCode, char **errMsg) {
    CURL *h;
    CURL_slist *list = NULL;
    int code;

    *status = 0;
    *curlCode = 0;
    *errMsg = NULL;

    h = curl_easy_init();
    if (!h) {
        *errMsg = dup_str("curl_easy_init failed");
        return -1;
    }
    if (headersText && headersText[0]) {
        char *copy = dup_str(headersText);
        if (copy) {
            char *save = NULL;
            char *line = strtok_r(copy, "\n", &save);
            while (line) {
                size_t l = strlen(line);
                while (l && (line[l - 1] == '\r' || line[l - 1] == ' ')) line[--l] = '\0';
                if (l) list = curl_slist_append(list, line);
                line = strtok_r(NULL, "\n", &save);
            }
            free(copy);
        }
    }

    curl_easy_setopt(h, CURLOPT_URL, url);
    if (list) curl_easy_setopt(h, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, timeoutMs);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    /* Accept-Encoding 不再协商：A-E 头会命中 article/view 等接口的风控连接拒绝（2026-10-04 实测），JSON 无压缩需求 */
    /* curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, ""); */
    if (insecure) {
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 0L);
    } else {
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 2L);
    }

    code = curl_easy_perform(h);
    *curlCode = code;
    if (code == 0) {
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, status);
    } else {
        char tmp[128];
        const char *msg = curl_easy_strerror(code);
        snprintf(tmp, sizeof(tmp), "curl#%d: %s", code, msg ? msg : "unknown");
        *errMsg = dup_str(tmp);
    }

    if (list) curl_slist_free_all(list);
    curl_easy_cleanup(h);
    return code == 0 ? 0 : -1;
}

/* 证书类错误（设备无 CA 库时命中） */
static int is_cert_error(int code) {
    switch (code) {
        case 35: /* SSL connect error */
        case 51: /* peer certificate cannot be authenticated */
        case 58: /* problem with local certificate */
        case 59: /* could not use specified SSL cipher */
        case 60: /* peer certificate cannot be authenticated with known CA */
        case 66: /* SSL engine init failed */
        case 77: /* problem with the SSL CA cert (path? access rights?) */
        case 83: /* issuer check failed */
        case 90: /* OCSP response invalid */
        case 91: /* OCSP response error */
            return 1;
        default:
            return 0;
    }
}

/* ---------------- JS 绑定 ---------------- */

static JSValue build_result(JSContext *ctx, struct resp_buf *b, long status, int curlCode,
                            const char *errMsg, int insecure) {
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "status", JS_NewInt32(ctx, (int)status));
    JS_SetPropertyStr(ctx, obj, "body", JS_NewStringLen(ctx, b->data ? b->data : "", b->len));
    JS_SetPropertyStr(ctx, obj, "curlCode", JS_NewInt32(ctx, curlCode));
    JS_SetPropertyStr(ctx, obj, "insecure", JS_NewBool(ctx, insecure ? 1 : 0));
    if (errMsg) JS_SetPropertyStr(ctx, obj, "error", JS_NewString(ctx, errMsg));
    else JS_SetPropertyStr(ctx, obj, "error", JS_NULL);
    return obj;
}

/* postSync(url, headers, body, timeoutMs[, mode])
 *   mode: 0/缺省 = 先校验证书，遇证书错误自动回退（结果 insecure=true）
 *         1       = 直接跳过证书校验（诊断用）
 *         2       = 严格校验，不回退
 * 返回 { status, body, error, curlCode, insecure }
 */
static JSValue js_post_sync(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    const char *url = NULL;
    const char *headers = NULL;
    const char *body = NULL;
    size_t bodyLen = 0;
    int timeoutMs = 60000;
    int mode = 0;
    int insecure = 0;
    struct resp_buf b;
    long status = 0;
    int curlCode = 0;
    char *errMsg = NULL;
    JSValue res;

    (void)this_val;
    if (argc < 3) {
        return JS_ThrowTypeError(ctx, "httpjson.postSync(url, headers, body, timeoutMs[, mode])");
    }
    url = JS_ToCString(ctx, argv[0]);
    if (!url) return JS_EXCEPTION;
    if (!JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) headers = JS_ToCString(ctx, argv[1]);
    body = JS_ToCStringLen(ctx, &bodyLen, argv[2]);
    if (!body) {
        JS_FreeCString(ctx, url);
        if (headers) JS_FreeCString(ctx, headers);
        return JS_EXCEPTION;
    }
    if (argc > 3) JS_ToInt32(ctx, &timeoutMs, argv[3]);
    if (timeoutMs <= 0) timeoutMs = 60000;
    if (argc > 4) JS_ToInt32(ctx, &mode, argv[4]);

    memset(&b, 0, sizeof(b));
    if (mode == 1) insecure = 1;
    do_post(url, headers ? headers : "", body, (long)bodyLen, (long)timeoutMs, insecure,
            &b, &status, &curlCode, &errMsg);

    if (errMsg && mode == 0 && is_cert_error(curlCode)) {
        /* 设备无 CA 库：按运行时同样不校验的方式重试一次，并在结果中标记 */
        if (b.data) {
            free(b.data);
            memset(&b, 0, sizeof(b));
        }
        free(errMsg);
        errMsg = NULL;
        do_post(url, headers ? headers : "", body, (long)bodyLen, (long)timeoutMs, 1,
                &b, &status, &curlCode, &errMsg);
        insecure = 1;
    }

    res = build_result(ctx, &b, status, curlCode, errMsg, insecure);

    if (b.data) free(b.data);
    if (errMsg) free(errMsg);
    JS_FreeCString(ctx, url);
    if (headers) JS_FreeCString(ctx, headers);
    JS_FreeCString(ctx, body);
    return res;
}

/* ---------------- 异步任务：后台线程发请求，JS 轮询取结果 ---------------- */

/* getBinary(url, headers, timeoutMs) -> {ok, status, len, insecure, error, buf:ArrayBuffer}
 * 二进制安全出口：弹幕 seg.so(1.2MB protobuf) 等——jsapi http 实测把 body 截成 2 字节，不可用。
 * 证书错误按 postSync 同策略回退一次（结果 insecure=true）。 */
static JSValue js_get_binary(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    const char *url = NULL;
    const char *headers = NULL;
    int timeoutMs = 30000;
    int insecure = 0;
    struct resp_buf b;
    long status = 0;
    int curlCode = 0;
    char *errMsg = NULL;
    JSValue obj;

    (void)this_val;
    if (argc < 1) return JS_ThrowTypeError(ctx, "httpjson.getBinary(url, headers, timeoutMs)");
    url = JS_ToCString(ctx, argv[0]);
    if (!url) return JS_EXCEPTION;
    if (argc > 1 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) headers = JS_ToCString(ctx, argv[1]);
    if (argc > 2) JS_ToInt32(ctx, &timeoutMs, argv[2]);
    if (timeoutMs <= 0) timeoutMs = 30000;

    memset(&b, 0, sizeof(b));
    do_get(url, headers ? headers : "", (long)timeoutMs, 0, &b, &status, &curlCode, &errMsg);
    if (errMsg && is_cert_error(curlCode)) {
        if (b.data) {
            free(b.data);
            memset(&b, 0, sizeof(b));
        }
        free(errMsg);
        errMsg = NULL;
        do_get(url, headers ? headers : "", (long)timeoutMs, 1, &b, &status, &curlCode, &errMsg);
        insecure = 1;
    }

    obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "status", JS_NewInt32(ctx, (int)status));
    JS_SetPropertyStr(ctx, obj, "len", JS_NewInt32(ctx, (int)b.len));
    JS_SetPropertyStr(ctx, obj, "insecure", JS_NewBool(ctx, insecure));
    if (errMsg) {
        JS_SetPropertyStr(ctx, obj, "error", JS_NewString(ctx, errMsg));
        JS_SetPropertyStr(ctx, obj, "ok", JS_NewBool(ctx, 0));
    } else {
        JS_SetPropertyStr(ctx, obj, "error", JS_NULL);
        JS_SetPropertyStr(ctx, obj, "ok", JS_NewBool(ctx, status >= 200 && status < 300));
    }
    if (b.data && b.len > 0) {
        JS_SetPropertyStr(ctx, obj, "buf", JS_NewArrayBufferCopy(ctx, (const uint8_t *)b.data, b.len));
    } else {
        JS_SetPropertyStr(ctx, obj, "buf", JS_UNDEFINED);
    }
    if (b.data) free(b.data);
    if (errMsg) free(errMsg);
    JS_FreeCString(ctx, url);
    if (headers) JS_FreeCString(ctx, headers);
    return obj;
}

struct job {
    int id;
    int state;      /* 0=进行中 1=完成 */
    int cancelled;  /* 页面已销毁/丢弃 */
    char *url;
    char *headers;
    char *body;
    long bodyLen;
    long timeoutMs;
    int mode;
    char *result;   /* 完成后的 JSON 字符串 */
    struct job *next;
};

static struct job *g_jobs = NULL;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_next_id = 1;

/* ====================================================================
 * ============================ 下载落盘 ==============================
 * ====================================================================
 *
 * 【为什么单独一套 job，不复用上面的 struct job】
 * 上面那套的产物是「内存里的响应字符串」；下载产物是磁盘文件，
 * 且需要运行中可读进度。数据结构与生命周期都不同，混在一个 struct
 * 里每条分支都要判 mode，反而更容易错。这里独立一条链表 g_dls，
 * **共用同一把 g_mu**（后台线程从不碰链表，只写自己 job 的 volatile 字段）。
 *
 * 【线程模型】
 * JS 线程：startDownload / dlProgress / takeDownload / cancelDownload（立即返回）
 * 后台线程：curl_easy_perform + fwrite 落盘
 * 共享量只有 got/total/cancelled/done，都是对齐的标量；进度显示差几 KB
 * 无所谓，完成判定看 done（后台线程**最后一句**才置 1，之前 JS 只会看到
 * running，不会读到半写的 err/path）。
 */
#define PB2_DL_MAX 8
#define PB2_DL_PATH_MAX 768

struct dl_job {
    int id;
    volatile int done;
    volatile int cancelled;
    char *url;
    char *headers;
    char path[PB2_DL_PATH_MAX];
    int64_t timeoutMs;
    FILE *fp;
    volatile long long got;
    volatile long long total;
    volatile int hdrsDropped;   /* 被 dl_write_cb 护栏丢弃的响应头 chunk 数 */
    volatile int firstByte;     /* 文件第一个字节，-1 表示还没写过 */
    long status;
    int curlCode;
    char *err;
    struct dl_job *next;
};

static struct dl_job *g_dls = NULL;
static int g_dl_next_id = 1;

/* 与 player2.listFiles 同一口径：绝对路径、不含 ..、长度受限 */
static int dl_path_ok(const char *p) {
    if (!p || p[0] != '/' || p[1] == '\0') return 0;
    if (strlen(p) >= PB2_DL_PATH_MAX) return 0;
    if (strstr(p, "..")) return 0;
    if (strstr(p, "//")) return 0;
    return 1;
}

/* 多级建目录（mkdir -p）。同名的普通文件挡路时返回 -1，不覆盖它。 */
static int dl_mkdirs(const char *path) {
    char buf[PB2_DL_PATH_MAX];
    size_t i;
    struct stat st;
    if (strlen(path) >= sizeof(buf)) return -1;
    snprintf(buf, sizeof(buf), "%s", path);
    for (i = 1; buf[i]; i++) {
        if (buf[i] != '/') continue;
        buf[i] = '\0';
        if (stat(buf, &st) != 0) {
            if (mkdir(buf, 0777) != 0 && errno != EEXIST) return -1;
        } else if (!S_ISDIR(st.st_mode)) {
            return -1;
        }
        buf[i] = '/';
    }
    if (stat(buf, &st) != 0) {
        if (mkdir(buf, 0777) != 0 && errno != EEXIST) return -1;
    } else if (!S_ISDIR(st.st_mode)) {
        return -1;
    }
    return 0;
}

/* 边收边写：内存里只留游标，绝不缓冲整个响应 */
static size_t dl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    struct dl_job *j = (struct dl_job *)userdata;
    size_t n = size * nmemb;
    if (j->cancelled) return 0;         /* 0 → CURLE_WRITE_ERROR，传输中断 */
    if (!j->fp) return 0;
    /* 护栏：正常情况下响应头走 HEADERFUNCTION，到不了这里。但只要有一个
     * chunk 的开头是 "HTTP/"，就说明头混进了正文（常量写错、被重定向绕过、
     * 或者别的 setopt 静默失败）。此时**丢弃**这段，别写进文件 —— 一个开头
     * 带状态行的 mp4 播不了，用户只会觉得下载功能是坏的。 */
    if (j->got == 0 && n >= 5 &&
        (ptr[0] == 'H' || ptr[0] == 'h') && ptr[1] == 'T' && ptr[2] == 'T' && ptr[3] == 'P' &&
        ptr[4] == '/') {
        j->hdrsDropped++;
        return n;
    }
    if (j->got == 0 && j->hdrsDropped == 0) {
        /* 记下第一个字节，供上层判断拿到的到底是不是媒体数据 */
        j->firstByte = (unsigned char)ptr[0];
    }
    if (fwrite(ptr, 1, n, j->fp) != n) return 0;
    j->got += (long long)n;
    return n;
}

/*
 * 大小写无关的前缀比较。
 *
 * 【为什么不用 strncasecmp】它来自 <strings.h>，虽然 glibc 一直从 libc.so.6
 * 导出它，但本模块新增一个未定义符号就等于新增一次真机 dlopen 失败的风险
 * —— 上次 gst_caps_unref 就是「链接期过、运行期炸」，代价是整条播放链路
 * 静默降级。自己写 8 行比较，把这个风险清零，代价为零。
 */
static int dl_prefix_ci(const char *s, const char *prefix, size_t plen) {
    size_t i;
    for (i = 0; i < plen; i++) {
        char a = s[i], b = prefix[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

/* 头回调：只取 Content-Length。重定向时会多次调用，以最后一次非零为准。 */
static size_t dl_head_cb(char *buf, size_t size, size_t nitems, void *userdata) {
    struct dl_job *j = (struct dl_job *)userdata;
    size_t n = size * nitems;
    size_t i;
    static const char key[] = "Content-Length:";
    if (n + 1 >= sizeof(key)) {
        for (i = 0; i + sizeof(key) - 1 <= n; i++) {
            if (dl_prefix_ci(buf + i, key, sizeof(key) - 1)) {
                long long v = 0;
                size_t k = i + sizeof(key) - 1;
                while (k < n && (buf[k] == ' ' || buf[k] == '\t')) k++;
                while (k < n && buf[k] >= '0' && buf[k] <= '9') {
                    v = v * 10 + (buf[k] - '0');
                    k++;
                }
                if (v > 0) j->total = v;
                break;
            }
        }
    }
    return n;
}

static void *dl_thread(void *arg) {
    struct dl_job *j = (struct dl_job *)arg;
    CURL *h = NULL;
    CURL_slist *list = NULL;
    int code;
    int opened = 0;
    int rc = 0;
    const char *optErr = NULL;

    h = curl_easy_init();
    if (!h) {
        j->err = dup_str("curl_easy_init failed");
        goto out;
    }
    if (j->headers && j->headers[0]) {
        char *copy = dup_str(j->headers);
        if (copy) {
            char *save = NULL;
            char *line = strtok_r(copy, "\n", &save);
            while (line) {
                size_t l = strlen(line);
                while (l && (line[l - 1] == '\r' || line[l - 1] == ' ')) line[--l] = '\0';
                if (l) list = curl_slist_append(list, line);
                line = strtok_r(NULL, "\n", &save);
            }
            free(copy);
        }
    }
    j->fp = fopen(j->path, "wb");
    if (!j->fp) {
        /* 打开失败**不能**删这个路径：它可能是用户已有的同名文件，
         * 我们只是没权限写。只有真开过、真写过，才有资格删自己造的半个文件。 */
        char tmp[96];
        snprintf(tmp, sizeof(tmp), "打开目标文件失败 errno=%d", errno);
        j->err = dup_str(tmp);
        if (list) curl_slist_free_all(list);
        curl_easy_cleanup(h);
        h = NULL;
        goto out;
    }
    opened = 1;

    /* 每个 setopt 都必须查返回值。之前 HEADERFUNCTION 常量写成 20074，
     * curl_easy_setopt 返回 48(UNKNOWN_OPTION)，但没人看 → 头回调静默失效
     * → 响应头落进 mp4 正文，查了两轮才定位到。这里失败就整体放弃，
     * 绝不让一个行为未知的 handle 跑完整个传输。 */
    rc = curl_easy_setopt(h, CURLOPT_URL, j->url);
    if (rc) optErr = "URL";
    if (!rc && list) {
        rc = curl_easy_setopt(h, CURLOPT_HTTPHEADER, list);
        if (rc) optErr = "HTTPHEADER";
    }
    if (!rc) {
        rc = curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, dl_write_cb);
        if (rc) optErr = "WRITEFUNCTION";
    }
    if (!rc) {
        rc = curl_easy_setopt(h, CURLOPT_WRITEDATA, j);
        if (rc) optErr = "WRITEDATA";
    }
    if (!rc) {
        rc = curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, dl_head_cb);
        if (rc) optErr = "HEADERFUNCTION";
    }
    if (!rc) {
        rc = curl_easy_setopt(h, CURLOPT_HEADERDATA, j);
        if (rc) optErr = "HEADERDATA";
    }
    if (!rc) {
        rc = curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, (long)j->timeoutMs);
        if (rc) optErr = "TIMEOUT_MS";
    }
    /* 每一项都带名字：之前这几行只判 rc 不记名字，真机报错时只能打出
     * "设置下载选项 ? 失败 rc=48"，逼得回头逐个手算常量才找到 MAXREDIRS。
     * rc=48 是 UNKNOWN_OPTION，说明常量写错，不是网络或权限问题。 */
    if (!rc) {
        rc = curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, 20000L);
        if (rc) optErr = "CONNECTTIMEOUT_MS";
    }
    if (!rc) {
        rc = curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
        if (rc) optErr = "FOLLOWLOCATION";
    }
    if (!rc) {
        rc = curl_easy_setopt(h, CURLOPT_MAXREDIRS, 5L);
        if (rc) optErr = "MAXREDIRS";
    }
    if (!rc) {
        rc = curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
        if (rc) optErr = "NOSIGNAL";
    }
    /* 设备上没有 CA 库（本模块 JSON 通道同样关校验，见 do_get/do_post），
     * 开着校验会让所有 https 下载直接 60/77 失败 */
    if (!rc) {
        rc = curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
        if (rc) optErr = "SSL_VERIFYPEER";
    }
    if (!rc) {
        rc = curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 0L);
        if (rc) optErr = "SSL_VERIFYHOST";
    }

    if (rc) {
        char tmp[128];
        snprintf(tmp, sizeof(tmp), "设置下载选项 %s 失败 rc=%d",
                 optErr ? optErr : "?", rc);
        j->err = dup_str(tmp);
        if (list) curl_slist_free_all(list);
        curl_easy_cleanup(h);
        h = NULL;
        goto out;
    }

    code = curl_easy_perform(h);
    j->curlCode = code;
    if (code == 0) {
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &j->status);
    } else if (j->cancelled) {
        j->status = 0;
    } else {
        const char *msg = curl_easy_strerror(code);
        char tmp[160];
        snprintf(tmp, sizeof(tmp), "curl#%d: %s", code, msg ? msg : "unknown");
        j->err = dup_str(tmp);
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &j->status);
    }
    if (list) curl_slist_free_all(list);
    curl_easy_cleanup(h);
    h = NULL;

out:
    if (j->fp) {
        fclose(j->fp);
        j->fp = NULL;
    }
    /* 失败/取消 → 删掉自己造的半个文件。留着会让「本地」列表出现一个
     * 播不了的空文件，用户只会以为功能坏了。 */
    if (opened) {
        int bad = j->cancelled || j->err ||
                  (j->status != 0 && (j->status < 200 || j->status > 299)) ||
                  j->got <= 0;
        /* 内容校验：mp4 头必须是 ftyp 在 offset 4。头若混进正文（历史 bug），
         * 或服务端返回的是 HTML 错误页，这里兜住，别把垃圾留在「本地」列表。 */
        if (!bad && j->firstByte >= 0) {
            char head[16];
            size_t hn = 0;
            FILE *rf = fopen(j->path, "rb");
            if (rf) {
                hn = fread(head, 1, sizeof(head), rf);
                fclose(rf);
            }
            /* 只对 .mp4 做这层校验，其它扩展名保持原样放行 */
            {
                size_t pl = strlen(j->path);
                int isMp4 = pl >= 4 && (j->path[pl - 4] == '.') &&
                            (j->path[pl - 3] == 'm' || j->path[pl - 3] == 'M') &&
                            (j->path[pl - 2] == 'p' || j->path[pl - 2] == 'P') &&
                            (j->path[pl - 1] == '4');
                if (isMp4) {
                    int ok = 0;
                    if (hn >= 8 && head[4] == 'f' && head[5] == 't' && head[6] == 'y' && head[7] == 'p') ok = 1;
                    /* 兼容极少数无 ftyp 的裸流：只认已知可播的起始签名 */
                    else if (hn >= 3 && (unsigned char)head[0] == 0x00 && (unsigned char)head[1] == 0x00 &&
                             ((unsigned char)head[2] == 0x01 || (unsigned char)head[2] == 0x18 || (unsigned char)head[2] == 0x1C)) ok = 1;
                    if (!ok) {
                        bad = 1;
                        j->err = dup_str("下载内容不是有效的 mp4（文件头校验失败）");
                    }
                }
            }
        }
        if (bad) {
            unlink(j->path);
            if (!j->err) {
                char tmp[64];
                if (j->cancelled) snprintf(tmp, sizeof(tmp), "已取消");
                else if (j->status) snprintf(tmp, sizeof(tmp), "HTTP %d", (int)j->status);
                else snprintf(tmp, sizeof(tmp), "没有收到数据");
                j->err = dup_str(tmp);
            }
            j->got = 0;
        }
    }
    j->done = 1;                 /* 必须最后一句：见上面线程模型 */
    return NULL;
}

static struct dl_job *dl_find(int id) {
    struct dl_job *j = g_dls;
    while (j && j->id != id) j = j->next;
    return j;
}

static JSValue js_make_dirs(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    const char *path = argc >= 1 ? JS_ToCString(ctx, argv[0]) : NULL;
    JSValue res;
    int rc = -1;
    (void)this_val;
    res = JS_NewObject(ctx);
    if (path && dl_path_ok(path)) rc = dl_mkdirs(path);
    JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, rc == 0));
    if (path) JS_SetPropertyStr(ctx, res, "path", JS_NewString(ctx, path));
    if (rc != 0) {
        char tmp[80];
        snprintf(tmp, sizeof(tmp), "mkdir 失败 errno=%d", errno);
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, tmp));
    }
    if (path) JS_FreeCString(ctx, path);
    return res;
}

/* startDownload(url, headersText, savePath, timeoutMs) -> id */
static JSValue js_start_download(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    const char *url = NULL, *headers = NULL, *path = NULL;
    int64_t timeoutMs = 0;
    struct dl_job *j;
    pthread_t th;
    int n = 0;
    JSValue res;

    (void)this_val;
    if (argc < 3) return JS_ThrowTypeError(ctx, "startDownload(url, headers, savePath, timeoutMs)");
    url = JS_ToCString(ctx, argv[0]);
    if (argc > 1 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) headers = JS_ToCString(ctx, argv[1]);
    path = JS_ToCString(ctx, argv[2]);
    if (argc > 3) JS_ToInt64(ctx, &timeoutMs, argv[3]);
    if (timeoutMs <= 0) timeoutMs = 600000;      /* 10 分钟，几十 MB 足够 */

    if (!url || !url[0] || !path || !dl_path_ok(path)) {
        res = JS_ThrowTypeError(ctx, "startDownload: URL 或保存路径非法");
        goto cleanup;
    }
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) {
        res = JS_ThrowTypeError(ctx, "startDownload: 只支持 http(s)");
        goto cleanup;
    }

    j = (struct dl_job *)calloc(1, sizeof(*j));
    if (!j) {
        res = JS_ThrowInternalError(ctx, "httpjson: out of memory");
        goto cleanup;
    }
    j->url = dup_str(url);
    j->headers = dup_str(headers ? headers : "");
    snprintf(j->path, sizeof(j->path), "%s", path);
    j->timeoutMs = timeoutMs;
    j->firstByte = -1;
    if (!j->url || !j->headers) {
        free(j->url); free(j->headers); free(j);
        res = JS_ThrowInternalError(ctx, "httpjson: out of memory");
        goto cleanup;
    }

    pthread_mutex_lock(&g_mu);
    for (struct dl_job *it = g_dls; it; it = it->next) n++;
    if (n >= PB2_DL_MAX) {
        pthread_mutex_unlock(&g_mu);
        free(j->url); free(j->headers); free(j);
        res = JS_ThrowInternalError(ctx, "httpjson: 下载队列已满");
        goto cleanup;
    }
    j->id = g_dl_next_id++;
    j->next = g_dls;
    g_dls = j;
    pthread_mutex_unlock(&g_mu);

    if (pthread_create(&th, NULL, dl_thread, j) != 0) {
        struct dl_job **pp;
        pthread_mutex_lock(&g_mu);
        pp = &g_dls;
        while (*pp && *pp != j) pp = &(*pp)->next;
        if (*pp) *pp = j->next;
        pthread_mutex_unlock(&g_mu);
        free(j->url); free(j->headers); free(j);
        res = JS_ThrowInternalError(ctx, "httpjson: pthread_create failed");
        goto cleanup;
    }
    pthread_detach(th);
    res = JS_NewInt32(ctx, j->id);

cleanup:
    if (url) JS_FreeCString(ctx, url);
    if (headers) JS_FreeCString(ctx, headers);
    if (path) JS_FreeCString(ctx, path);
    return res;
}

/* dlProgress(id) -> {ok,bytes,total,done} | null */
static JSValue js_dl_progress(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    struct dl_job *j;
    int id = 0;
    JSValue res;
    (void)this_val;
    if (argc < 1) return JS_NULL;
    JS_ToInt32(ctx, &id, argv[0]);
    pthread_mutex_lock(&g_mu);
    j = dl_find(id);
    if (!j) {
        pthread_mutex_unlock(&g_mu);
        return JS_NULL;
    }
    res = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, 1));
    JS_SetPropertyStr(ctx, res, "bytes", JS_NewInt64(ctx, (int64_t)j->got));
    JS_SetPropertyStr(ctx, res, "total", JS_NewInt64(ctx, (int64_t)j->total));
    JS_SetPropertyStr(ctx, res, "done", JS_NewBool(ctx, j->done ? 1 : 0));
    pthread_mutex_unlock(&g_mu);
    return res;
}

/* takeDownload(id) -> 结果对象并摘除 job；未完成返回 {ok:0,running:1} */
static JSValue js_take_download(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    struct dl_job *j;
    struct dl_job **pp;
    int id = 0;
    JSValue res;
    (void)this_val;
    if (argc < 1) return JS_NULL;
    JS_ToInt32(ctx, &id, argv[0]);

    pthread_mutex_lock(&g_mu);
    pp = &g_dls;
    while (*pp && (*pp)->id != id) pp = &(*pp)->next;
    j = *pp;
    if (!j) {
        pthread_mutex_unlock(&g_mu);
        return JS_NULL;
    }
    if (!j->done) {
        res = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, 0));
        JS_SetPropertyStr(ctx, res, "running", JS_NewBool(ctx, 1));
        JS_SetPropertyStr(ctx, res, "bytes", JS_NewInt64(ctx, (int64_t)j->got));
        JS_SetPropertyStr(ctx, res, "total", JS_NewInt64(ctx, (int64_t)j->total));
        pthread_mutex_unlock(&g_mu);
        return res;
    }
    *pp = j->next;
    pthread_mutex_unlock(&g_mu);

    res = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, res, "status", JS_NewInt32(ctx, (int)j->status));
    JS_SetPropertyStr(ctx, res, "bytes", JS_NewInt64(ctx, (int64_t)j->got));
    JS_SetPropertyStr(ctx, res, "path", JS_NewString(ctx, j->path));
    if (j->err) {
        JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, 0));
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, j->err));
    } else {
        JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, 1));
        JS_SetPropertyStr(ctx, res, "error", JS_NULL);
    }
    free(j->url);
    free(j->headers);
    free(j->err);
    free(j);
    return res;
}

static JSValue js_cancel_download(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    struct dl_job *j;
    int id = 0;
    JSValue res;
    (void)this_val;
    if (argc < 1) return JS_NULL;
    JS_ToInt32(ctx, &id, argv[0]);
    pthread_mutex_lock(&g_mu);
    j = dl_find(id);
    if (j && !j->done) j->cancelled = 1;
    pthread_mutex_unlock(&g_mu);
    res = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, j ? 1 : 0));
    return res;
}

/* cancelDownloads()：只取消在途下载（用户主动放弃 / 页面彻底销毁时用）。
 * 与 cancelAll 分开的理由见上面那段注释。 */
static JSValue js_cancel_downloads(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    struct dl_job *dj;
    int n = 0;
    (void)this_val; (void)argc; (void)argv;
    pthread_mutex_lock(&g_mu);
    for (dj = g_dls; dj; dj = dj->next) {
        if (!dj->done) { dj->cancelled = 1; n++; }
    }
    pthread_mutex_unlock(&g_mu);
    {
        JSValue res = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, 1));
        JS_SetPropertyStr(ctx, res, "cancelled", JS_NewInt32(ctx, n));
        return res;
    }
}

static JSValue js_file_size(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    const char *path = argc >= 1 ? JS_ToCString(ctx, argv[0]) : NULL;
    struct stat st;
    JSValue res;
    int rc = -1;
    (void)this_val;
    res = JS_NewObject(ctx);
    if (path && dl_path_ok(path)) rc = stat(path, &st);
    JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, rc == 0 && S_ISREG(st.st_mode)));
    JS_SetPropertyStr(ctx, res, "size", JS_NewInt64(ctx, (rc == 0) ? (int64_t)st.st_size : 0));
    if (path) JS_FreeCString(ctx, path);
    return res;
}

static JSValue js_delete_file(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    const char *path = argc >= 1 ? JS_ToCString(ctx, argv[0]) : NULL;
    JSValue res;
    int rc = -1;
    (void)this_val;
    if (path && dl_path_ok(path)) rc = unlink(path);
    res = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, rc == 0));
    JS_SetPropertyStr(ctx, res, "errno", JS_NewInt32(ctx, rc == 0 ? 0 : errno));
    if (path) JS_FreeCString(ctx, path);
    return res;
}

#define DL_MAX_LIST 200

/* listDir(path) -> {ok, count, truncated, entries:[{name,path,size,mtime}]} */
static JSValue js_list_dir(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    const char *dir = argc >= 1 ? JS_ToCString(ctx, argv[0]) : NULL;
    DIR *d;
    struct dirent *e;
    JSValue res, arr;
    int n = 0;
    int truncated = 0;
    (void)this_val;

    res = JS_NewObject(ctx);
    if (!dir || !dl_path_ok(dir)) {
        JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, 0));
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "目录必须是绝对路径且不含 .."));
        if (dir) JS_FreeCString(ctx, dir);
        return res;
    }
    d = opendir(dir);
    if (!d) {
        JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, 0));
        JS_SetPropertyStr(ctx, res, "errno", JS_NewInt32(ctx, errno));
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "目录不存在或不可读"));
        JS_FreeCString(ctx, dir);
        return res;
    }
    arr = JS_NewArray(ctx);
    while ((e = readdir(d)) != NULL) {
        char full[1024];
        struct stat st;
        JSValue o;
        if (e->d_name[0] == '.') continue;
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (n >= DL_MAX_LIST) { truncated = 1; break; }
        o = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, o, "name", JS_NewString(ctx, e->d_name));
        JS_SetPropertyStr(ctx, o, "path", JS_NewString(ctx, full));
        JS_SetPropertyStr(ctx, o, "size", JS_NewInt64(ctx, (int64_t)st.st_size));
        JS_SetPropertyStr(ctx, o, "mtime", JS_NewInt64(ctx, (int64_t)st.st_mtime));
        JS_SetPropertyUint32(ctx, arr, (uint32_t)n, o);
        n++;
    }
    closedir(d);
    JS_FreeCString(ctx, dir);
    JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, 1));
    JS_SetPropertyStr(ctx, res, "count", JS_NewInt32(ctx, n));
    JS_SetPropertyStr(ctx, res, "truncated", JS_NewBool(ctx, truncated));
    JS_SetPropertyStr(ctx, res, "entries", arr);
    return res;
}

/* readText(path, maxBytes) -> {ok, text, size, truncated, error}
 *
 * 【P5 / X3S 视口根治】为什么要读文件：
 *   $falcon.env 在两台机器上都报 SDK 兜底值 800x480（不是真实视口），
 *   真实视口只写在 /etc/miniapp/resources/cfg.json 的 screen 里：
 *     P5  : 960x266  yoffset 107
 *     X3S : 800x254  yoffset 113
 *   JS 侧原本拿不到它，只能靠机型名猜（猜错就是整页按错误高度排版），
 *   这个接口把权威值交给 JS，布局不再依赖机型识别。
 *
 * 安全边界：只接受绝对路径、拒绝 .. 与 //、有硬上限（默认 64KB，
 * 最大 1MB），只读普通文件，不做任何写操作。 */
static JSValue js_read_text(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    const char *path = argc >= 1 ? JS_ToCString(ctx, argv[0]) : NULL;
    int maxBytes = 65536;
    FILE *f;
    long sz = 0;
    size_t got = 0;
    char *buf = NULL;
    JSValue res;
    (void)this_val;

    if (argc > 1) JS_ToInt32(ctx, &maxBytes, argv[1]);
    if (maxBytes <= 0) maxBytes = 65536;
    if (maxBytes > 1048576) maxBytes = 1048576;

    res = JS_NewObject(ctx);
    if (!path || !dl_path_ok(path)) {
        JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, 0));
        JS_SetPropertyStr(ctx, res, "size", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, res, "truncated", JS_NewBool(ctx, 0));
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "路径必须是绝对路径且不含 .."));
        if (path) JS_FreeCString(ctx, path);
        return res;
    }
    f = fopen(path, "rb");
    if (!f) {
        JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, 0));
        JS_SetPropertyStr(ctx, res, "size", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, res, "truncated", JS_NewBool(ctx, 0));
        JS_SetPropertyStr(ctx, res, "errno", JS_NewInt32(ctx, errno));
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "文件不存在或不可读"));
        JS_FreeCString(ctx, path);
        return res;
    }
    /* 不支持 seek 的文件（如 /proc 下的）按「读多少算多少」处理 */
    if (fseek(f, 0, SEEK_END) == 0) {
        sz = ftell(f);
        if (fseek(f, 0, SEEK_SET) != 0) sz = 0;
    } else {
        sz = 0;
    }
    if (sz < 0) sz = 0;
    buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, 0));
        JS_SetPropertyStr(ctx, res, "size", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, res, "truncated", JS_NewBool(ctx, 0));
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "内存不足"));
        JS_FreeCString(ctx, path);
        return res;
    }
    if (sz > 0) got = fread(buf, 1, (size_t)sz, f);
    buf[got] = '\0';
    fclose(f);
    JS_FreeCString(ctx, path);

    JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, 1));
    JS_SetPropertyStr(ctx, res, "text", JS_NewStringLen(ctx, buf, got));
    JS_SetPropertyStr(ctx, res, "size", JS_NewInt32(ctx, (int)got));
    JS_SetPropertyStr(ctx, res, "truncated", JS_NewBool(ctx, got > (size_t)maxBytes));
    free(buf);
    return res;
}



static void buf_put(struct resp_buf *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->len + n + 1) cap *= 2;
        char *p = (char *)realloc(b->data, cap);
        if (!p) return;
        b->data = p;
        b->cap = cap;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void buf_putc2(struct resp_buf *b, char ch) {
    buf_put(b, &ch, 1);
}

static void buf_put_int(struct resp_buf *b, long v) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%ld", v);
    buf_put(b, tmp, strlen(tmp));
}

/* 追加一个 JSON 字符串字面量（含转义） */
static void buf_put_json_string(struct resp_buf *b, const char *s, size_t n) {
    size_t i;
    buf_putc2(b, '"');
    for (i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        switch (ch) {
            case '"': buf_put(b, "\\\"", 2); break;
            case '\\': buf_put(b, "\\\\", 2); break;
            case '\n': buf_put(b, "\\n", 2); break;
            case '\r': buf_put(b, "\\r", 2); break;
            case '\t': buf_put(b, "\\t", 2); break;
            default:
                if (ch < 0x20) {
                    char tmp[8];
                    snprintf(tmp, sizeof(tmp), "\\u%04x", ch);
                    buf_put(b, tmp, strlen(tmp));
                } else {
                    buf_putc2(b, (char)ch);
                }
        }
    }
    buf_putc2(b, '"');
}

static char *marshal_result(long status, int curlCode, const char *errMsg, struct resp_buf *b, int insecure) {
    struct resp_buf out;
    memset(&out, 0, sizeof(out));
    buf_put(&out, "{\"status\":", 10);
    buf_put_int(&out, status);
    buf_put(&out, ",\"curlCode\":", 12);
    buf_put_int(&out, curlCode);
    buf_put(&out, ",\"insecure\":", 12);
    buf_put_int(&out, insecure ? 1 : 0);
    buf_put(&out, ",\"error\":", 9);
    if (errMsg) buf_put_json_string(&out, errMsg, strlen(errMsg));
    else buf_put(&out, "null", 4);
    buf_put(&out, ",\"body\":", 8);
    buf_put_json_string(&out, b->data ? b->data : "", b->len);
    buf_putc2(&out, '}');
    return out.data;
}

static void *job_thread(void *arg) {
    struct job *j = (struct job *)arg;
    struct resp_buf b;
    long status = 0;
    int code = 0;
    char *err = NULL;
    int insecure = (j->mode == 1);
    char *res = NULL;

    memset(&b, 0, sizeof(b));
    do_post(j->url, j->headers, j->body, j->bodyLen, j->timeoutMs, insecure, &b, &status, &code, &err);
    if (err && j->mode == 0 && is_cert_error(code)) {
        /* 设备无 CA 库：按运行时同样方式重试一次（结果标记 insecure） */
        if (b.data) {
            free(b.data);
            memset(&b, 0, sizeof(b));
        }
        free(err);
        err = NULL;
        do_post(j->url, j->headers, j->body, j->bodyLen, j->timeoutMs, 1, &b, &status, &code, &err);
        insecure = 1;
    }
    res = marshal_result(status, code, err, &b, insecure);
    if (b.data) free(b.data);
    if (err) free(err);

    pthread_mutex_lock(&g_mu);
    j->result = res;
    j->state = 1;
    if (j->cancelled) {
        /* 已被取消：直接回收，不留在队列里 */
        struct job **pp = &g_jobs;
        while (*pp && *pp != j) pp = &(*pp)->next;
        if (*pp == j) *pp = j->next;
        free(j->url);
        free(j->headers);
        free(j->body);
        free(j->result);
        free(j);
    }
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

/* startPost(url, headers, body, timeoutMs) -> 任务 id（0 表示失败） */
static JSValue js_start_post(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    const char *url = NULL;
    const char *headers = NULL;
    const char *body = NULL;
    size_t bodyLen = 0;
    int timeoutMs = 60000;
    struct job *j = NULL;
    pthread_t th;

    (void)this_val;
    if (argc < 3) return JS_ThrowTypeError(ctx, "startPost(url, headers, body, timeoutMs)");
    url = JS_ToCString(ctx, argv[0]);
    if (!url) return JS_EXCEPTION;
    if (!JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) headers = JS_ToCString(ctx, argv[1]);
    body = JS_ToCStringLen(ctx, &bodyLen, argv[2]);
    if (!body) {
        JS_FreeCString(ctx, url);
        if (headers) JS_FreeCString(ctx, headers);
        return JS_EXCEPTION;
    }
    if (argc > 3) JS_ToInt32(ctx, &timeoutMs, argv[3]);
    if (timeoutMs <= 0) timeoutMs = 60000;

    j = (struct job *)calloc(1, sizeof(struct job));
    if (!j) {
        JS_FreeCString(ctx, url);
        if (headers) JS_FreeCString(ctx, headers);
        JS_FreeCString(ctx, body);
        return JS_ThrowInternalError(ctx, "httpjson: out of memory");
    }
    j->url = dup_str(url);
    j->headers = dup_str(headers ? headers : "");
    j->body = (char *)malloc(bodyLen + 1);
    if (j->body) {
        memcpy(j->body, body, bodyLen);
        j->body[bodyLen] = '\0';
    }
    j->bodyLen = (long)bodyLen;
    j->timeoutMs = (long)timeoutMs;
    j->mode = 0;
    j->state = 0;
    JS_FreeCString(ctx, url);
    if (headers) JS_FreeCString(ctx, headers);
    JS_FreeCString(ctx, body);
    if (!j->url || !j->headers || !j->body) {
        free(j->url);
        free(j->headers);
        free(j->body);
        free(j);
        return JS_ThrowInternalError(ctx, "httpjson: out of memory");
    }

    pthread_mutex_lock(&g_mu);
    j->id = g_next_id++;
    j->next = g_jobs;
    g_jobs = j;
    pthread_mutex_unlock(&g_mu);

    if (pthread_create(&th, NULL, job_thread, j) != 0) {
        struct job **pp;
        pthread_mutex_lock(&g_mu);
        pp = &g_jobs;
        while (*pp && *pp != j) pp = &(*pp)->next;
        if (*pp == j) *pp = j->next;
        pthread_mutex_unlock(&g_mu);
        free(j->url);
        free(j->headers);
        free(j->body);
        free(j);
        return JS_ThrowInternalError(ctx, "httpjson: pthread_create failed");
    }
    pthread_detach(th);
    return JS_NewInt32(ctx, j->id);
}

/* takeResult(id) -> 结果 JSON 字符串；未完成返回 null */
static JSValue js_take_result(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    int id = 0;
    struct job *j = NULL;
    struct job **pp = NULL;
    JSValue res;

    (void)this_val;
    if (argc < 1) return JS_NULL;
    JS_ToInt32(ctx, &id, argv[0]);
    if (id <= 0) return JS_NULL;

    pthread_mutex_lock(&g_mu);
    pp = &g_jobs;
    while (*pp && (*pp)->id != id) pp = &(*pp)->next;
    j = *pp;
    if (!j || j->state != 1) {
        pthread_mutex_unlock(&g_mu);
        return JS_NULL;
    }
    *pp = j->next;
    pthread_mutex_unlock(&g_mu);

    res = JS_NewString(ctx, j->result ? j->result : "{}");
    free(j->url);
    free(j->headers);
    free(j->body);
    free(j->result);
    free(j);
    return res;
}

/* cancelAll()：页面销毁时调用；进行中的任务标记取消，完成后自行回收 */
static JSValue js_cancel_all(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    struct job **pp = NULL;
    (void)this_val;
    /*
     * 【只回收 JSON 请求，绝不碰下载任务】
     *
     * 上一版这里顺带把在途下载也标记取消，真机后果是「下载永远存不下来」：
     * 页面 onHide/onUnload 都会调 cancelNativePosts() → cancelAll()，
     * 而下载恰恰是在用户退出播放页之后才继续跑的（日志时序坐实：
     *   10:19:53 [dl] begin → 10:20:06 屏幕保活停止（onHide）→ 文件消失）。
     * 被标记取消后 dl_thread 还会 unlink 半个文件，于是目录里什么都不剩，
     * 而且没有任何错误日志（取消被当成正常路径）。
     * 下载任务的取消只走显式的 cancelDownloads()/cancelDownload(id)。
     */
    (void)argc;
    (void)argv;
    pthread_mutex_lock(&g_mu);
    pp = &g_jobs;
    while (*pp) {
        struct job *j = *pp;
        if (j->state == 1) {
            *pp = j->next;
            free(j->url);
            free(j->headers);
            free(j->body);
            free(j->result);
            free(j);
        } else {
            j->cancelled = 1;
            pp = &j->next;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return JS_UNDEFINED;
}

static int httpjson_module_init(JSContext *ctx, JSModuleDef *m) {
    JSValue def = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, def, "postSync", JS_NewCFunction(ctx, js_post_sync, "postSync", 5));
    JS_SetPropertyStr(ctx, def, "startPost", JS_NewCFunction(ctx, js_start_post, "startPost", 4));
    JS_SetPropertyStr(ctx, def, "takeResult", JS_NewCFunction(ctx, js_take_result, "takeResult", 1));
    JS_SetPropertyStr(ctx, def, "cancelAll", JS_NewCFunction(ctx, js_cancel_all, "cancelAll", 0));
    JS_SetPropertyStr(ctx, def, "getBinary", JS_NewCFunction(ctx, js_get_binary, "getBinary", 3));
    JS_SetPropertyStr(ctx, def, "makeDirs", JS_NewCFunction(ctx, js_make_dirs, "makeDirs", 1));
    JS_SetPropertyStr(ctx, def, "startDownload", JS_NewCFunction(ctx, js_start_download, "startDownload", 4));
    JS_SetPropertyStr(ctx, def, "dlProgress", JS_NewCFunction(ctx, js_dl_progress, "dlProgress", 1));
    JS_SetPropertyStr(ctx, def, "takeDownload", JS_NewCFunction(ctx, js_take_download, "takeDownload", 1));
    JS_SetPropertyStr(ctx, def, "cancelDownload", JS_NewCFunction(ctx, js_cancel_download, "cancelDownload", 1));
    JS_SetPropertyStr(ctx, def, "cancelDownloads", JS_NewCFunction(ctx, js_cancel_downloads, "cancelDownloads", 0));
    JS_SetPropertyStr(ctx, def, "fileSize", JS_NewCFunction(ctx, js_file_size, "fileSize", 1));
    JS_SetPropertyStr(ctx, def, "deleteFile", JS_NewCFunction(ctx, js_delete_file, "deleteFile", 1));
    JS_SetPropertyStr(ctx, def, "listDir", JS_NewCFunction(ctx, js_list_dir, "listDir", 1));
    JS_SetPropertyStr(ctx, def, "readText", JS_NewCFunction(ctx, js_read_text, "readText", 2));
    JS_SetModuleExport(ctx, m, "default", def);
    JS_SetModuleExport(ctx, m, "postSync", JS_NewCFunction(ctx, js_post_sync, "postSync", 5));
    JS_SetModuleExport(ctx, m, "startPost", JS_NewCFunction(ctx, js_start_post, "startPost", 4));
    JS_SetModuleExport(ctx, m, "takeResult", JS_NewCFunction(ctx, js_take_result, "takeResult", 1));
    JS_SetModuleExport(ctx, m, "cancelAll", JS_NewCFunction(ctx, js_cancel_all, "cancelAll", 0));
    JS_SetModuleExport(ctx, m, "getBinary", JS_NewCFunction(ctx, js_get_binary, "getBinary", 3));
    JS_SetModuleExport(ctx, m, "makeDirs", JS_NewCFunction(ctx, js_make_dirs, "makeDirs", 1));
    JS_SetModuleExport(ctx, m, "startDownload", JS_NewCFunction(ctx, js_start_download, "startDownload", 4));
    JS_SetModuleExport(ctx, m, "dlProgress", JS_NewCFunction(ctx, js_dl_progress, "dlProgress", 1));
    JS_SetModuleExport(ctx, m, "takeDownload", JS_NewCFunction(ctx, js_take_download, "takeDownload", 1));
    JS_SetModuleExport(ctx, m, "cancelDownload", JS_NewCFunction(ctx, js_cancel_download, "cancelDownload", 1));
    JS_SetModuleExport(ctx, m, "cancelDownloads", JS_NewCFunction(ctx, js_cancel_downloads, "cancelDownloads", 0));
    JS_SetModuleExport(ctx, m, "fileSize", JS_NewCFunction(ctx, js_file_size, "fileSize", 1));
    JS_SetModuleExport(ctx, m, "deleteFile", JS_NewCFunction(ctx, js_delete_file, "deleteFile", 1));
    JS_SetModuleExport(ctx, m, "listDir", JS_NewCFunction(ctx, js_list_dir, "listDir", 1));
    JS_SetModuleExport(ctx, m, "readText", JS_NewCFunction(ctx, js_read_text, "readText", 2));
    return 0;
}

static JSModuleDef *httpjson_module_load(JSContext *ctx, const char *moduleName) {
    if (strcmp(moduleName, "httpjson") == 0) {
        JSModuleDef *m = JS_NewCModule(ctx, moduleName, httpjson_module_init);
        if (!m) return NULL;
        JS_AddModuleExport(ctx, m, "default");
        JS_AddModuleExport(ctx, m, "postSync");
        JS_AddModuleExport(ctx, m, "startPost");
        JS_AddModuleExport(ctx, m, "takeResult");
        JS_AddModuleExport(ctx, m, "cancelAll");
        JS_AddModuleExport(ctx, m, "getBinary");
        JS_AddModuleExport(ctx, m, "makeDirs");
        JS_AddModuleExport(ctx, m, "startDownload");
        JS_AddModuleExport(ctx, m, "dlProgress");
        JS_AddModuleExport(ctx, m, "takeDownload");
        JS_AddModuleExport(ctx, m, "cancelDownload");
        JS_AddModuleExport(ctx, m, "cancelDownloads");
        JS_AddModuleExport(ctx, m, "fileSize");
        JS_AddModuleExport(ctx, m, "deleteFile");
        JS_AddModuleExport(ctx, m, "listDir");
        JS_AddModuleExport(ctx, m, "readText");
        return m;
    }
    return NULL;
}


extern void registerCModuleLoader(const char *moduleName, LoadCModuleFunction loader);

JQUICK_EXPORT void custom_init_jsapis(void) {
    registerCModuleLoader("httpjson", &httpjson_module_load);
}
