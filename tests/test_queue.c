/*
 * test_queue.c — 排隊與 IPC 模組的多行程測試（不需要網路）
 *
 *   T1 號碼唯一性：多個行程同時取號，號碼無重複、無遺漏
 *   T2 無鎖對照組：以 -DQUEUE_NO_LOCK 編譯時執行，證明沒有 Lock 會重複號碼
 *   T3 取號與叫號並行：叫號嚴格依序，總數一致
 *   T4 佇列滿／空與環狀繞回
 *   T5 Robust 復原：持鎖行程當掉後，其他行程能繼續
 *   T6 資源釋放：/dev/shm 物件建立與刪除、Worker 不能刪除、attach
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "queue.h"

#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SHM_PATH "/dev/shm" QUEUE_SHM_NAME

static int g_failed = 0;

#define CHECK(cond, ...)                                              \
    do {                                                              \
        if (cond) {                                                   \
            printf("  [PASS] " __VA_ARGS__);                          \
        } else {                                                      \
            printf("  [FAIL] " __VA_ARGS__);                          \
            g_failed++;                                               \
        }                                                             \
        printf("\n");                                                 \
    } while (0)

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* 配置一塊 fork 後父子共用的匿名記憶體（測試收集結果用） */
static void *shared_alloc(size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        exit(1);
    }
    return p;
}

static void wait_all(int n)
{
    for (int i = 0; i < n; i++)
        wait(NULL);
}

static void must_create(void)
{
    int rc = queue_shm_create();
    if (rc != QUEUE_OK) {
        fprintf(stderr, "queue_shm_create: %s (%s)\n",
                queue_strerror(rc), strerror(errno));
        exit(1);
    }
}

/* ============================================================
 * T1 / T2：N 個行程各取號 M 次，檢查號碼是否重複
 * 回傳重複號碼數量
 * ============================================================ */
static int race_take(int nproc, int per_proc, int verbose)
{
    must_create();

    size_t total = (size_t)nproc * per_proc;
    uint32_t *got = shared_alloc(total * sizeof(uint32_t));

    double t0 = now_sec();
    for (int w = 0; w < nproc; w++) {
        if (fork() == 0) {
            for (int i = 0; i < per_proc; i++) {
                queue_take_result_t r;
                got[(size_t)w * per_proc + i] =
                    (queue_take_ticket(w, &r) == QUEUE_OK) ? r.ticket_no : 0;
            }
            _exit(0);
        }
    }
    wait_all(nproc);
    double elapsed = now_sec() - t0;

    /* 統計重複 / 遺漏 */
    uint8_t *seen = calloc(total + 2, 1);
    size_t dup = 0, failed = 0, out_of_range = 0;
    for (size_t i = 0; i < total; i++) {
        uint32_t t = got[i];
        if (t == 0)            { failed++; continue; }
        if (t > total)         { out_of_range++; continue; }
        if (seen[t]++)         dup++;
    }
    size_t missing = 0;
    for (size_t t = 1; t <= total; t++)
        if (!seen[t]) missing++;

    queue_stats_t st;
    queue_status_t ss;
    queue_get_stats(&st, &ss);

    if (verbose) {
        printf("  %d 個行程 x %d 次取號 = %zu 次，耗時 %.3f 秒（%.0f 次/秒）\n",
               nproc, per_proc, total, elapsed, total / elapsed);
        printf("  最後發出號碼 = %u，重複 = %zu，遺漏 = %zu，失敗 = %zu\n",
               ss.last_issued, dup, missing, failed);
        printf("  各 Worker 處理數：");
        for (int w = 0; w < nproc; w++)
            printf("%llu ", (unsigned long long)st.per_worker[w]);
        printf("\n");
    }

#ifndef QUEUE_NO_LOCK
    CHECK(dup == 0, "沒有重複號碼");
    CHECK(missing == 0 && failed == 0 && out_of_range == 0, "號碼 1..%zu 全部發出、無遺漏", total);
    CHECK(ss.last_issued == total, "最後號碼 = %zu", total);
    CHECK(st.take_count == total && st.total_requests == total, "統計 take_count = total_requests = %zu", total);
#endif

    free(seen);
    munmap(got, total * sizeof(uint32_t));
    queue_shm_destroy();
    return (int)dup;
}

#ifndef QUEUE_NO_LOCK
/* ============================================================
 * T3：取號與叫號同時進行
 * ============================================================ */
static void test_concurrent_take_call(void)
{
    const int TAKERS = 4, CALLERS = 4, PER = 20000;
    const size_t TOTAL = (size_t)TAKERS * PER;
    printf("\n[T3] 取號 %d 行程 x %d 次，同時叫號 %d 行程 + 查詢 1 行程\n",
           TAKERS, PER, CALLERS);
    must_create();

    volatile int *takers_done = shared_alloc(sizeof(int));
    volatile int *query_bad   = shared_alloc(sizeof(int));
    uint32_t *called = shared_alloc((size_t)CALLERS * TOTAL * sizeof(uint32_t));
    size_t   *ncalled = shared_alloc(CALLERS * sizeof(size_t));

    for (int w = 0; w < TAKERS; w++) {
        if (fork() == 0) {
            queue_take_result_t r;
            for (int i = 0; i < PER; i++)
                queue_take_ticket(w, &r);
            __sync_fetch_and_add(takers_done, 1);
            _exit(0);
        }
    }
    for (int c = 0; c < CALLERS; c++) {
        if (fork() == 0) {
            int wid = TAKERS + c;
            uint32_t *mine = called + (size_t)c * TOTAL;
            size_t k = 0;
            for (;;) {
                queue_call_result_t r;
                int rc = queue_call_next(wid, &r);
                if (rc == QUEUE_OK) {
                    mine[k++] = r.ticket_no;
                } else if (rc == QUEUE_ERR_EMPTY) {
                    if (*takers_done == TAKERS) {
                        /* 取號全部結束後再確認一次真的空了 */
                        if (queue_call_next(wid, &r) == QUEUE_OK) {
                            mine[k++] = r.ticket_no;
                            continue;
                        }
                        break;
                    }
                    sched_yield();
                } else {
                    break;
                }
            }
            ncalled[c] = k;
            _exit(0);
        }
    }
    /* 查詢行程：持續檢查快照是否合理 */
    if (fork() == 0) {
        int wid = TAKERS + CALLERS;
        while (*takers_done < TAKERS) {
            queue_status_t s;
            if (queue_query(wid, 0, &s) != QUEUE_OK ||
                s.current_called > s.last_issued ||
                s.waiting_count != s.last_issued - s.current_called)
                *query_bad = 1;
        }
        _exit(0);
    }
    wait_all(TAKERS + CALLERS + 1);

    /* 驗證：每個叫號行程看到的號碼嚴格遞增；全部合起來 = 1..TOTAL 各一次 */
    int ordered = 1;
    uint8_t *seen = calloc(TOTAL + 2, 1);
    size_t dup = 0, sum = 0;
    for (int c = 0; c < CALLERS; c++) {
        uint32_t *mine = called + (size_t)c * TOTAL;
        for (size_t i = 0; i < ncalled[c]; i++) {
            if (i > 0 && mine[i] <= mine[i - 1]) ordered = 0;
            if (mine[i] == 0 || mine[i] > TOTAL || seen[mine[i]]++) dup++;
        }
        sum += ncalled[c];
        printf("  叫號行程 %d 叫了 %zu 個號碼\n", c, ncalled[c]);
    }

    queue_stats_t st;
    queue_status_t ss;
    queue_get_stats(&st, &ss);

    CHECK(ordered, "每個叫號行程拿到的號碼嚴格遞增");
    CHECK(dup == 0 && sum == TOTAL, "全部 %zu 個號碼都被叫到且只叫一次", TOTAL);
    CHECK(st.take_count == TOTAL && st.call_count == TOTAL, "take_count = call_count = %zu", TOTAL);
    CHECK(ss.waiting_count == 0, "最後等待人數 = 0");
    CHECK(*query_bad == 0, "查詢行程看到的快照永遠一致（%llu 次查詢）",
          (unsigned long long)st.query_count);
    printf("  平均等待 %.3f ms，最長等待 %.3f ms\n",
           st.call_count ? st.total_wait_ns / 1e6 / st.call_count : 0.0,
           st.max_wait_ns / 1e6);

    free(seen);
    queue_shm_destroy();
}

/* ============================================================
 * T4：佇列滿 / 空 / 環狀繞回 / 查詢狀態 / 參數檢查
 * ============================================================ */
static void test_full_empty(void)
{
    const uint32_t CAP = QUEUE_CAPACITY;
    printf("\n[T4] 佇列滿／空、環狀繞回（容量 %u）\n", CAP);
    must_create();

    queue_take_result_t t;
    queue_call_result_t c;
    queue_status_t s;
    queue_stats_t st;

    CHECK(queue_call_next(0, &c) == QUEUE_ERR_EMPTY, "空佇列叫號 → QUEUE_ERR_EMPTY");

    int ok = 1;
    for (uint32_t i = 1; i <= CAP; i++)
        if (queue_take_ticket(0, &t) != QUEUE_OK || t.ticket_no != i || t.waiting_ahead != i - 1)
            ok = 0;
    CHECK(ok, "連續取號 %u 次，號碼與前面人數正確", CAP);
    CHECK(queue_take_ticket(0, &t) == QUEUE_ERR_FULL, "第 %u 次取號 → QUEUE_ERR_FULL", CAP + 1);

    CHECK(queue_call_next(1, &c) == QUEUE_OK && c.ticket_no == 1 && c.remaining == CAP - 1,
          "叫號 → 1 號，剩 %u 人", CAP - 1);
    CHECK(queue_take_ticket(0, &t) == QUEUE_OK && t.ticket_no == CAP + 1,
          "叫走一人後可再取號 → %u 號（環狀繞回到槽位 %u）", CAP + 1, (CAP + 1) % CAP);

    queue_query(2, 1, &s);
    CHECK(s.state == TICKET_CALLED, "查詢 1 號 → 已叫過");
    queue_query(2, 2, &s);
    CHECK(s.state == TICKET_WAITING && s.ahead == 0, "查詢 2 號 → 等待中，前面 0 人");
    queue_query(2, CAP + 1, &s);
    CHECK(s.state == TICKET_WAITING && s.ahead == CAP - 1, "查詢 %u 號 → 等待中，前面 %u 人", CAP + 1, CAP - 1);
    queue_query(2, CAP + 5, &s);
    CHECK(s.state == TICKET_NOT_ISSUED, "查詢 %u 號 → 尚未發出", CAP + 5);
    queue_query(2, 0, &s);
    CHECK(s.state == TICKET_NONE && s.current_called == 1 && s.waiting_count == CAP,
          "整體狀態：目前叫到 1 號，等待 %u 人", CAP);

    ok = 1;
    for (uint32_t i = 2; i <= CAP + 1; i++)
        if (queue_call_next(1, &c) != QUEUE_OK || c.ticket_no != i)
            ok = 0;
    CHECK(ok, "繞回後仍依序叫號 2..%u", CAP + 1);
    CHECK(queue_call_next(1, &c) == QUEUE_ERR_EMPTY, "全部叫完 → QUEUE_ERR_EMPTY");

    queue_get_stats(&st, NULL);
    CHECK(st.rejected_full == 1 && st.call_empty == 2, "統計：rejected_full = 1，call_empty = 2");

    CHECK(queue_take_ticket(-1, &t) == QUEUE_ERR_INVALID, "worker_id = -1 → QUEUE_ERR_INVALID");
    CHECK(queue_take_ticket(QUEUE_MAX_WORKERS, &t) == QUEUE_ERR_INVALID, "worker_id = %d → QUEUE_ERR_INVALID", QUEUE_MAX_WORKERS);
    CHECK(queue_take_ticket(0, NULL) == QUEUE_ERR_INVALID, "out = NULL → QUEUE_ERR_INVALID");

    queue_shm_destroy();
    CHECK(queue_take_ticket(0, &t) == QUEUE_ERR_NOT_INIT, "destroy 後呼叫 → QUEUE_ERR_NOT_INIT");
}

/* ============================================================
 * T5：Robust mutex — 持鎖行程當掉
 * ============================================================ */
static void test_robust(void)
{
    printf("\n[T5] Robust 復原：Worker 持有鎖時當掉\n");
    must_create();

    queue_take_result_t t;
    queue_call_result_t c;
    for (int i = 0; i < 3; i++)
        queue_take_ticket(0, &t);          /* 發出 1, 2, 3 */

    /* 子行程：拿鎖 → 寫了一半的取號（未到提交點）→ 直接死掉，不解鎖 */
    pid_t pid = fork();
    if (pid == 0) {
        queue_shm_t *s = queue_debug_shm();
        pthread_mutex_lock(&s->lock);
        queue_ticket_t *slot = &s->ring[s->next_ticket % s->capacity];
        slot->ticket_no = 0xDEADBEEF;      /* 寫到一半的垃圾 */
        printf("  子行程 %d 取得鎖後當掉（_exit，未解鎖）\n", getpid());
        fflush(stdout);
        _exit(1);
    }
    waitpid(pid, NULL, 0);

    /* 另一個 Worker 在鎖被佔住時嘗試取號：應該被復原而不是死鎖 */
    int rc = queue_take_ticket(1, &t);
    CHECK(rc == QUEUE_OK, "其他 Worker 仍可取號（沒有死鎖）");
    CHECK(t.ticket_no == 4, "拿到 4 號：未提交的操作等同沒發生，號碼不重複也不跳號");

    queue_stats_t st;
    queue_get_stats(&st, NULL);
    CHECK(st.lock_recoveries == 1, "lock_recoveries = 1");

    int ok = 1;
    for (uint32_t i = 1; i <= 4; i++)
        if (queue_call_next(2, &c) != QUEUE_OK || c.ticket_no != i)
            ok = 0;
    CHECK(ok, "復原後叫號正常：1, 2, 3, 4");

    queue_shm_destroy();
}

/* ============================================================
 * T6：資源釋放
 * ============================================================ */
static void test_cleanup(void)
{
    printf("\n[T6] 資源建立與釋放（%s）\n", SHM_PATH);
    must_create();
    CHECK(access(SHM_PATH, F_OK) == 0, "create 後 %s 存在", SHM_PATH);

    /* Worker（非建立者）呼叫 destroy 不會刪掉共享記憶體 */
    pid_t pid = fork();
    if (pid == 0) {
        queue_shm_destroy();
        _exit(0);
    }
    waitpid(pid, NULL, 0);
    CHECK(access(SHM_PATH, F_OK) == 0, "Worker 呼叫 destroy 不會刪除共享記憶體");

    /* 獨立行程 attach：看到同一份資料 */
    queue_take_result_t t;
    queue_take_ticket(0, &t);
    volatile int *seen = shared_alloc(sizeof(int));
    pid = fork();
    if (pid == 0) {
        queue_shm_detach();
        queue_status_t s;
        if (queue_shm_attach() == QUEUE_OK && queue_query(0, 0, &s) == QUEUE_OK)
            *seen = (int)s.last_issued;
        queue_shm_detach();
        _exit(0);
    }
    waitpid(pid, NULL, 0);
    CHECK(*seen == 1, "attach 的行程看到相同資料（last_issued = 1）");

    CHECK(queue_shm_destroy() == QUEUE_OK, "Master destroy 成功");
    CHECK(access(SHM_PATH, F_OK) != 0, "destroy 後 %s 已消失", SHM_PATH);
    CHECK(queue_shm_destroy() == QUEUE_OK, "重複 destroy 不會出錯");
    CHECK(queue_shm_attach() == QUEUE_ERR_NOT_INIT, "destroy 後 attach → QUEUE_ERR_NOT_INIT");
}

#endif /* !QUEUE_NO_LOCK */

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);

#ifdef QUEUE_NO_LOCK
    printf("[T2] 無鎖對照組（-DQUEUE_NO_LOCK）：8 個行程同時取號\n");
    (void)g_failed;
    int dup = 0;
    for (int round = 1; round <= 5 && dup == 0; round++)
        dup = race_take(8, 10000, 1);
    if (dup > 0)
        printf("  >>> 出現 %d 個重複號碼：沒有 Lock，兩位客人會拿到相同號碼！\n", dup);
    else
        printf("  >>> 這次運氣好沒有撞號，請再執行一次\n");
    return 0;
#else
    printf("[T1] 號碼唯一性：8 個行程同時取號\n");
    race_take(8, 10000, 1);
    test_concurrent_take_call();
    test_full_empty();
    test_robust();
    test_cleanup();

    printf("\n==== %s（失敗 %d 項）====\n", g_failed ? "測試失敗" : "全部通過", g_failed);
    return g_failed ? 1 : 0;
#endif
}
