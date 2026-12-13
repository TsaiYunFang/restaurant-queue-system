/*
 * client/client.c —— 餐廳排隊系統 正常 Client（D 負責）
 *
 * 啟動時選擇身分，只顯示該身分可用的功能：
 *   顧客：1 取號（OP_TAKE）、2 查詢排隊狀態（OP_QUERY）
 *         取號後啟動背景 thread，每 3 秒用獨立連線查詢一次，狀態有變化時通知。
 *   店員：1 叫下一位（OP_CALL）、2 查詢排隊狀態（OP_QUERY）、3 伺服器統計（OP_STATS）
 *
 * 注意：身分只是介面上的分流。依 SPEC，CALL_NEXT 不實作身分驗證，
 *       Server 不會檢查送出請求的是顧客還是店員。
 *
 * 依 SPEC：Server 每條連線只處理一個請求，所以每次操作都重新連線。
 *
 * 用法：./bin/client <host> <port> [customer|staff]
 *   例：./bin/client 127.0.0.1 9000          （啟動後詢問身分）
 *       ./bin/client 127.0.0.1 9000 staff    （直接進入店員模式）
 */
#include "protocol.h"

#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define TIMEOUT_SEC         5      /* 與 Server 的 5 秒逾時一致 */
#define POLL_INTERVAL_MS    3000   /* 背景查詢間隔 */
#define POLL_STEP_MS        100    /* 睡眠切成小段，離開時不必等滿 3 秒 */

#define RC_CONNECT_FAIL     (-10)  /* 連線失敗 */
#define RC_OPCODE_MISMATCH  (-11)  /* 回應的 opcode 與請求不同 */

/* ---------- 全域狀態 ---------- */
static const char *g_host;
static const char *g_port;

static _Atomic uint32_t g_ticket_no = 0;      /* 0 = 尚未取號 */
static _Atomic uint32_t g_take_current = 0;   /* 取號當下的目前叫號，避免第一次通知重複 */
static atomic_bool      g_stop = false;        /* 通知背景 thread 結束 */
static atomic_bool      g_watcher_running = false;
static bool             g_watcher_started = false;
static pthread_t        g_watcher;

static pthread_mutex_t  g_print_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---------- 共用小工具 ---------- */

/* 主 thread 與背景 thread 都會輸出，用鎖避免兩行文字交錯 */
static void say(const char *fmt, ...) {
    va_list ap;
    pthread_mutex_lock(&g_print_lock);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
    pthread_mutex_unlock(&g_print_lock);
}

static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

static const char *rc_str(int rc) {
    switch (rc) {
    case RC_CONNECT_FAIL:    return "無法連線到伺服器";
    case RC_OPCODE_MISMATCH: return "回應的指令與請求不符";
    case -1:                 return "連線中斷或逾時";
    case -2:                 return "回應封包 CRC 錯誤";
    case -3:                 return "回應封包長度錯誤";
    case -4:                 return "回應封包長度過大";
    default:                 return "未知錯誤";
    }
}

static const char *status_str(uint32_t st) {
    switch (st) {
    case ST_OK:             return "成功";
    case ST_EMPTY:          return "目前沒有客人在排隊";
    case ST_BAD_OPCODE:     return "指令錯誤";
    case ST_BAD_CRC:        return "封包損毀（CRC 錯誤）";
    case ST_BAD_LENGTH:     return "封包長度錯誤";
    case ST_INTERNAL_ERROR: return "伺服器內部錯誤";
    default:                return "未知狀態";
    }
}

/* 建立 TCP 連線並設定收送逾時；失敗回傳 -1 */
static int connect_to(const char *host, const char *port) {
    struct addrinfo hints, *res, *p;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0) return -1;

    int fd = -1;
    for (p = res; p != NULL; p = p->ai_next) {
        fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) continue;
        struct timeval tv = { TIMEOUT_SEC, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        if (connect(fd, p->ai_addr, p->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

/* 一次完整請求：連線 → 送出 → 接收 → 關閉。
 * 回傳 0 代表封包收送成功（業務結果另看 out->status），負值代表失敗。 */
static int do_request(uint16_t opcode, QueueReply *out) {
    int fd = connect_to(g_host, g_port);
    if (fd < 0) return RC_CONNECT_FAIL;

    int rc = send_request(fd, opcode);
    if (rc == 0) {
        uint16_t op = 0;
        rc = recv_reply(fd, &op, out);
        if (rc == 0 && op != opcode) rc = RC_OPCODE_MISMATCH;
    }
    close(fd);
    return rc;
}

/* ---------- 背景查詢 thread ---------- */

static void *watcher_main(void *arg) {
    (void)arg;
    bool lost = false;
    uint32_t last_current = UINT32_MAX, last_ticket = 0;

    while (!atomic_load(&g_stop)) {
        uint32_t my = atomic_load(&g_ticket_no);
        QueueReply r;
        int rc = do_request(OP_QUERY, &r);

        if (rc != 0) {
            if (!lost) say("\n[通知] 與伺服器失去連線（%s），持續重試中\n> ", rc_str(rc));
            lost = true;
        } else if (r.status != ST_OK) {
            say("\n[通知] 查詢失敗：%s\n> ", status_str(r.status));
        } else {
            if (lost) say("\n[通知] 已重新連線\n> ");
            lost = false;

            if (r.current >= my) {
                say("\n[通知] 輪到您了！請 #%u 號客人入座\n> ", my);
                break;
            }
            if (my != last_ticket) {                 /* 新號碼：以取號當下的狀態為基準 */
                last_ticket = my;
                last_current = atomic_load(&g_take_current);
            }
            if (r.current != last_current) {
                say("\n[通知] 目前叫號 #%u，您前面還有 %u 位\n> ",
                    r.current, my - r.current - 1);
                last_current = r.current;
            }
        }

        for (int t = 0; t < POLL_INTERVAL_MS / POLL_STEP_MS && !atomic_load(&g_stop); t++)
            sleep_ms(POLL_STEP_MS);
    }
    atomic_store(&g_watcher_running, false);
    return NULL;
}

/* 取號成功後呼叫。thread 還在跑就沿用（它會讀到新號碼）；已結束就重新啟動。 */
static void start_watcher(void) {
    if (g_watcher_started) {
        if (atomic_load(&g_watcher_running)) return;
        pthread_join(g_watcher, NULL);
        g_watcher_started = false;
    }
    atomic_store(&g_watcher_running, true);
    if (pthread_create(&g_watcher, NULL, watcher_main, NULL) != 0) {
        atomic_store(&g_watcher_running, false);
        say("無法啟動背景查詢 thread，請改用選項 2 手動查詢\n");
        return;
    }
    g_watcher_started = true;
}

static void stop_watcher(void) {
    atomic_store(&g_stop, true);
    if (g_watcher_started) pthread_join(g_watcher, NULL);
}

/* ---------- 四種操作 ---------- */

static bool request_ok(int rc, const QueueReply *r) {
    if (rc != 0) {
        say("錯誤：%s（%s:%s）\n", rc_str(rc), g_host, g_port);
        return false;
    }
    if (r->status != ST_OK) {
        say("伺服器回應：%s（status=%u）\n", status_str(r->status), r->status);
        return false;
    }
    return true;
}

static void cmd_take(void) {
    QueueReply r;
    int rc = do_request(OP_TAKE, &r);
    if (!request_ok(rc, &r)) return;

    uint32_t ahead = (r.ticket > r.current) ? r.ticket - r.current - 1 : 0;
    atomic_store(&g_take_current, r.current);
    atomic_store(&g_ticket_no, r.ticket);
    say("您的號碼：#%u，前面還有 %u 位（目前叫號 #%u）\n", r.ticket, ahead, r.current);
    say("已開始每 %d 秒自動查詢，輪到您時會通知\n", POLL_INTERVAL_MS / 1000);
    start_watcher();
}

static void cmd_query(void) {
    QueueReply r;
    int rc = do_request(OP_QUERY, &r);
    if (!request_ok(rc, &r)) return;

    say("目前叫號：#%u，等待人數：%u\n", r.current, r.waiting);
    uint32_t my = atomic_load(&g_ticket_no);
    if (my == 0) return;
    if (my <= r.current)
        say("您的號碼 #%u：已輪到您\n", my);
    else
        say("您的號碼 #%u：前面還有 %u 位\n", my, my - r.current - 1);
}

static void cmd_call(void) {
    QueueReply r;
    int rc = do_request(OP_CALL, &r);
    if (rc != 0) { request_ok(rc, &r); return; }
    if (r.status == ST_EMPTY) { say("目前沒有客人在排隊\n"); return; }
    if (!request_ok(rc, &r)) return;
    say("請 #%u 號客人入座，還有 %u 位等待\n", r.ticket, r.waiting);
}

static void cmd_stats(void) {
    QueueReply r;
    int rc = do_request(OP_STATS, &r);
    if (!request_ok(rc, &r)) return;
    say("伺服器累計請求數：%u（目前叫號 #%u，等待 %u 位）\n",
        r.total_requests, r.current, r.waiting);
}

/* ---------- 身分與選單 ---------- */

typedef enum { ROLE_NONE = 0, ROLE_CUSTOMER, ROLE_STAFF } role_t;

static role_t parse_role(const char *s) {
    if (strcmp(s, "customer") == 0) return ROLE_CUSTOMER;
    if (strcmp(s, "staff") == 0)    return ROLE_STAFF;
    return ROLE_NONE;
}

/* 讀一行並轉成整數；EOF 回傳 -1，不是數字回傳 -2 */
static long read_choice(void) {
    char line[64];
    if (fgets(line, sizeof line, stdin) == NULL) return -1;
    char *end;
    long v = strtol(line, &end, 10);
    if (end == line) return -2;
    return v;
}

/* 沒有在命令列指定身分時，啟動後詢問 */
static role_t ask_role(void) {
    for (;;) {
        say("\n請選擇身分：\n"
            "1. 顧客\n"
            "2. 店員\n"
            "0. 離開\n"
            "> ");
        long c = read_choice();
        if (c == -1 || c == 0) return ROLE_NONE;
        if (c == 1) return ROLE_CUSTOMER;
        if (c == 2) return ROLE_STAFF;
        say("請輸入 0 到 2\n");
    }
}

static void customer_loop(void) {
    for (;;) {
        say("\n===== 餐廳排隊系統（顧客）=====\n"
            "1. 取號\n"
            "2. 查詢排隊狀態\n"
            "0. 離開\n"
            "> ");
        long c = read_choice();
        if (c == -1 || c == 0) return;
        switch (c) {
        case 1: cmd_take();  break;
        case 2: cmd_query(); break;
        default: say("請輸入 0 到 2\n");
        }
    }
}

static void staff_loop(void) {
    for (;;) {
        say("\n===== 餐廳排隊系統（店員）=====\n"
            "1. 叫下一位\n"
            "2. 查詢排隊狀態\n"
            "3. 查看伺服器統計\n"
            "0. 離開\n"
            "> ");
        long c = read_choice();
        if (c == -1 || c == 0) return;
        switch (c) {
        case 1: cmd_call();  break;
        case 2: cmd_query(); break;
        case 3: cmd_stats(); break;
        default: say("請輸入 0 到 3\n");
        }
    }
}

/* ---------- main ---------- */

static void usage(const char *prog) {
    fprintf(stderr, "用法：%s <host> <port> [customer|staff]\n"
                    "例：  %s 127.0.0.1 9000\n"
                    "      %s 127.0.0.1 9000 staff\n", prog, prog, prog);
}

int main(int argc, char **argv) {
    if (argc != 3 && argc != 4) { usage(argv[0]); return 1; }
    char *end;
    long port = strtol(argv[2], &end, 10);
    if (*end != '\0' || port < 1 || port > 65535) {
        fprintf(stderr, "port 必須是 1 到 65535 的整數\n");
        return 1;
    }
    g_host = argv[1];
    g_port = argv[2];

    role_t role = ROLE_NONE;
    if (argc == 4) {
        role = parse_role(argv[3]);
        if (role == ROLE_NONE) {
            fprintf(stderr, "身分必須是 customer 或 staff\n");
            usage(argv[0]);
            return 1;
        }
    }

    signal(SIGPIPE, SIG_IGN);   /* Server 先關閉連線時，寫入不會讓程式被終止 */

    say("連線目標：%s:%s\n", g_host, g_port);
    if (role == ROLE_NONE) role = ask_role();

    if (role == ROLE_CUSTOMER) customer_loop();
    else if (role == ROLE_STAFF) staff_loop();

    stop_watcher();
    say("再見！\n");
    return 0;
}