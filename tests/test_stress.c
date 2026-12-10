/*
 * tests/test_stress.c —— 餐廳排隊系統 多執行緒壓力測試（D 負責）
 *
 * 流程：
 *   1. 建立 N 個 thread，每個 thread 先建立自己的 TCP 連線
 *   2. 全部到齊 barrier 後「同時」送出 OP_TAKE
 *   3. 統計成功／失敗、Latency（平均、最小、最大、P95）、Throughput
 *   4. 驗證號碼唯一且連續，再送 OP_QUERY、OP_STATS 檢查 Server 狀態
 *
 * 用法：./bin/stress_test <host> <port> <N> [result.csv]
 *   例：./bin/stress_test 127.0.0.1 9000 100
 *
 * 驗收時請在「剛啟動的 Server」上執行，號碼才會從 1 開始。
 * 回傳值：0 = 全部通過，1 = 有失敗或參數錯誤。
 */
#include "protocol.h"

#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define TIMEOUT_SEC         5
#define MAX_THREADS         20000
#define THREAD_STACK_SIZE   (256 * 1024)  /* 每個 thread 只需要很小的堆疊 */

#define RC_CONNECT_FAIL     (-10)
#define RC_OPCODE_MISMATCH  (-11)
#define RC_NOT_RUN          (-12)         /* 沒有連線所以沒送出 */

/* OP_STATS 的預期值尚待全組確認：A 的 SPEC 計入自己（N+1），C 的實作不計入（N） */

typedef struct {
    int      id;
    int      connected;     /* 1 = 連線成功 */
    int      rc;            /* 0 = 封包收送成功 */
    uint32_t status;
    uint32_t ticket_no;
    int64_t  t_send_ns;
    int64_t  t_recv_ns;
} result_t;

static const char        *g_host;
static const char        *g_port;
static result_t          *g_results;
static pthread_barrier_t  g_barrier;

/* ---------- 小工具 ---------- */

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static double ns_to_ms(int64_t ns) { return (double)ns / 1e6; }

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

/* 壓測結束後的單次請求（OP_QUERY、OP_STATS） */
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

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* 連線數多時，嘗試把檔案描述符上限調到 hard limit */
static void check_fd_limit(int n) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return;
    rlim_t need = (rlim_t)n + 32;
    if (rl.rlim_cur >= need) return;
    if (rl.rlim_max >= need) {
        rl.rlim_cur = need;
        if (setrlimit(RLIMIT_NOFILE, &rl) == 0) return;
    }
    fprintf(stderr, "警告：檔案描述符上限 %llu 小於需要的 %llu，部分連線可能失敗。\n"
                    "      請先執行：ulimit -n %llu\n",
            (unsigned long long)rl.rlim_cur, (unsigned long long)need,
            (unsigned long long)need);
}

/* ---------- worker thread ---------- */

static void *worker_main(void *arg) {
    result_t *res = arg;
    res->rc = RC_NOT_RUN;

    /* 1. 先建立連線 */
    int fd = connect_to(g_host, g_port);
    res->connected = (fd >= 0);

    /* 2. 等所有 thread 到齊。連線失敗的 thread 也一定要到，否則其他人會卡住 */
    pthread_barrier_wait(&g_barrier);

    if (fd < 0) {
        res->rc = RC_CONNECT_FAIL;
        return NULL;
    }

    /* 3. 同時送出取號請求，計時範圍：send_request 前 → recv_reply 完成 */
    QueueReply r;
    uint16_t op = 0;
    res->t_send_ns = now_ns();
    int rc = send_request(fd, OP_TAKE);
    if (rc == 0) {
        rc = recv_reply(fd, &op, &r);
        if (rc == 0 && op != OP_TAKE) rc = RC_OPCODE_MISMATCH;
    }
    res->t_recv_ns = now_ns();
    close(fd);

    res->rc = rc;
    if (rc == 0) {
        res->status = r.status;
        res->ticket_no = r.ticket;
    }
    return NULL;
}

/* ---------- 輸出 ---------- */

static void write_csv(const char *path, int n) {
    FILE *f = fopen(path, "w");
    if (f == NULL) { fprintf(stderr, "無法寫入 %s：%s\n", path, strerror(errno)); return; }
    fprintf(f, "id,connected,rc,status,ticket_no,latency_ms\n");
    for (int i = 0; i < n; i++) {
        const result_t *r = &g_results[i];
        double lat = (r->rc == 0) ? ns_to_ms(r->t_recv_ns - r->t_send_ns) : -1.0;
        fprintf(f, "%d,%d,%d,%u,%u,%.3f\n",
                r->id, r->connected, r->rc, r->status, r->ticket_no, lat);
    }
    fclose(f);
    printf("CSV written       : %s\n", path);
}

static const char *pass(bool ok) { return ok ? "PASS" : "FAIL"; }

/* ---------- main ---------- */

int main(int argc, char **argv) {
    if (argc < 4 || argc > 5) {
        fprintf(stderr, "用法：%s <host> <port> <N> [result.csv]\n"
                        "例：  %s 127.0.0.1 9000 100\n", argv[0], argv[0]);
        return 1;
    }
    char *end;
    long port = strtol(argv[2], &end, 10);
    if (*end != '\0' || port < 1 || port > 65535) {
        fprintf(stderr, "port 必須是 1 到 65535 的整數\n");
        return 1;
    }
    long nl = strtol(argv[3], &end, 10);
    if (*end != '\0' || nl < 1 || nl > MAX_THREADS) {
        fprintf(stderr, "N 必須是 1 到 %d 的整數\n", MAX_THREADS);
        return 1;
    }
    int n = (int)nl;
    g_host = argv[1];
    g_port = argv[2];
    const char *csv_path = (argc == 5) ? argv[4] : NULL;

    signal(SIGPIPE, SIG_IGN);
    check_fd_limit(n);

    g_results = calloc((size_t)n, sizeof(result_t));
    pthread_t *tids = calloc((size_t)n, sizeof(pthread_t));
    if (g_results == NULL || tids == NULL) { fprintf(stderr, "記憶體不足\n"); return 1; }

    /* N 個 worker + 主 thread，主 thread 才能在放行瞬間開始計時 */
    pthread_barrier_init(&g_barrier, NULL, (unsigned)n + 1);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, THREAD_STACK_SIZE);

    printf("Starting %d threads -> %s:%s ...\n", n, g_host, g_port);
    for (int i = 0; i < n; i++) {
        g_results[i].id = i;
        int err = pthread_create(&tids[i], &attr, worker_main, &g_results[i]);
        if (err != 0) {
            /* barrier 的人數已固定，缺一個就會全部卡住，只能直接結束 */
            fprintf(stderr, "無法建立第 %d 個 thread：%s，測試中止。"
                            "請減少 N 或檢查 ulimit -u\n", i, strerror(err));
            exit(1);
        }
    }
    pthread_attr_destroy(&attr);

    pthread_barrier_wait(&g_barrier);   /* 全部連線完成，一起放行 */
    int64_t t_start = now_ns();

    for (int i = 0; i < n; i++) pthread_join(tids[i], NULL);
    int64_t t_joined = now_ns();
    pthread_barrier_destroy(&g_barrier);

    /* ---------- 統計 ---------- */
    int connected = 0, ok = 0, fail_conn = 0, fail_io = 0, fail_status = 0;
    int64_t *lat = malloc(sizeof(int64_t) * (size_t)n);
    uint32_t *tickets = malloc(sizeof(uint32_t) * (size_t)n);
    if (lat == NULL || tickets == NULL) { fprintf(stderr, "記憶體不足\n"); return 1; }
    int64_t t_last_recv = t_start;

    for (int i = 0; i < n; i++) {
        const result_t *r = &g_results[i];
        if (r->connected) connected++;
        if (r->rc == RC_CONNECT_FAIL)  { fail_conn++;   continue; }
        if (r->rc != 0)                { fail_io++;     continue; }
        if (r->status != ST_OK)        { fail_status++; continue; }
        lat[ok] = r->t_recv_ns - r->t_send_ns;
        tickets[ok] = r->ticket_no;
        if (r->t_recv_ns > t_last_recv) t_last_recv = r->t_recv_ns;
        ok++;
    }

    printf("\n===== Stress Test Result =====\n");
    printf("Server            : %s:%s\n", g_host, g_port);
    printf("Threads (N)       : %d\n", n);
    printf("Connected         : %d / %d\n", connected, n);
    printf("Success / Failed  : %d / %d   (connect fail %d, I/O fail %d, status != OK %d)\n",
           ok, n - ok, fail_conn, fail_io, fail_status);

    printf("\n--- Latency (send_request 前 -> recv_reply 完成，不含 connect) ---\n");
    if (ok > 0) {
        qsort(lat, (size_t)ok, sizeof(int64_t), cmp_i64);
        int64_t sum = 0;
        for (int i = 0; i < ok; i++) sum += lat[i];
        int p95_idx = (95 * ok + 99) / 100 - 1;   /* ceil(0.95 * ok) - 1 */
        printf("Avg               : %.3f ms\n", ns_to_ms(sum) / ok);
        printf("Min / Max         : %.3f / %.3f ms\n", ns_to_ms(lat[0]), ns_to_ms(lat[ok - 1]));
        printf("P95               : %.3f ms\n", ns_to_ms(lat[p95_idx]));
    } else {
        printf("（沒有成功的請求）\n");
    }

    printf("\n--- Throughput (barrier 放行 -> 所有 thread join 完成) ---\n");
    double elapsed = (double)(t_joined - t_start) / 1e9;
    printf("Elapsed           : %.4f s\n", elapsed);
    if (ok > 0 && elapsed > 0)
        printf("Throughput        : %.1f req/s\n", ok / elapsed);
    else
        printf("Throughput        : N/A\n");

    double elapsed_recv = (double)(t_last_recv - t_start) / 1e9;
    if (ok > 0 && elapsed_recv > 0)
        printf("(參考：放行 -> 最後回應收到 %.4f s，%.1f req/s)\n",
               elapsed_recv, ok / elapsed_recv);

    /* ---------- 正確性驗證 ---------- */
    printf("\n--- Correctness ---\n");
    int dup = 0;
    bool contiguous = false;
    if (ok > 0) {
        qsort(tickets, (size_t)ok, sizeof(uint32_t), cmp_u32);
        for (int i = 1; i < ok; i++)
            if (tickets[i] == tickets[i - 1]) dup++;
        contiguous = (dup == 0 && tickets[0] == 1 && tickets[ok - 1] == (uint32_t)ok);
        printf("Duplicate tickets : %d        %s\n", dup, pass(dup == 0));
        printf("Ticket range      : %u..%u   %s%s\n", tickets[0], tickets[ok - 1],
               pass(contiguous), contiguous ? " (no gap)" : " (需在剛啟動的 Server 上測試)");
    }

    /* 先送 STATS 再送 QUERY，STATS 的數字才會對應 SPEC 驗收的「N 個取號 + 1 個 STATS」 */
    /* STATS 預期值尚待全組確認：A 的 SPEC 計入 STATS 本身（N+1），C 的實作不計入（N）。
     * 定案前兩者都接受；定案後把 STATS_ACCEPT_A 或 STATS_ACCEPT_C 改成 0。 */
    #define STATS_ACCEPT_A 1
    #define STATS_ACCEPT_C 1
    bool stats_ok = false;
    QueueReply s;
    int rc = do_request(OP_STATS, &s);
    if (rc == 0 && s.status == ST_OK) {
        uint32_t expect_a = (uint32_t)ok + 1, expect_c = (uint32_t)ok;
        stats_ok = (STATS_ACCEPT_A && s.total_requests == expect_a) ||
                   (STATS_ACCEPT_C && s.total_requests == expect_c);
        printf("STATS total_req   : %u      %s (A spec expects %u / C impl expects %u)\n",
               s.total_requests, pass(stats_ok), expect_a, expect_c);
    } else {
        printf("STATS             : 失敗（rc=%d, status=%u）  FAIL\n", rc, rc == 0 ? s.status : 0);
    }

    bool waiting_ok = false;
    QueueReply q;
    rc = do_request(OP_QUERY, &q);
    if (rc == 0 && q.status == ST_OK) {
        waiting_ok = (q.waiting == (uint32_t)ok);
        printf("QUERY waiting     : %u      %s (expect %d)\n", q.waiting, pass(waiting_ok), ok);
        printf("QUERY current     : %u\n", q.current);
    } else {
        printf("QUERY             : 失敗（rc=%d, status=%u）\n", rc, rc == 0 ? q.status : 0);
    }

    if (csv_path != NULL) { printf("\n"); write_csv(csv_path, n); }

    bool all_pass = (connected == n && ok == n && dup == 0 && contiguous &&
                     stats_ok && waiting_ok);
    printf("\nRESULT: %s\n", all_pass ? "PASS" : "FAIL");

    free(lat);
    free(tickets);
    free(tids);
    free(g_results);
    return all_pass ? 0 : 1;
}
