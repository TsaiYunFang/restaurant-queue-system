/*
 * queue_monitor.c — 即時監看排隊共享記憶體（獨立行程，用 queue_shm_attach）
 *
 * 用法：
 *   ./queue_monitor          每秒更新一次，Ctrl+C 離開
 *   ./queue_monitor -1       只印一次
 *
 * 適合在 Server 執行、Client 壓力測試時，開另一個終端機截圖。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "queue.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_sigint(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void print_once(void)
{
    queue_stats_t st;
    queue_status_t s;
    int rc = queue_get_stats(&st, &s);
    if (rc != QUEUE_OK) {
        printf("無法讀取：%s（Server 可能已關閉）\n", queue_strerror(rc));
        g_stop = 1;
        return;
    }

    double up = st.uptime_ns / 1e9;
    printf("========== 餐廳排隊狀態 (%s) ==========\n", QUEUE_SHM_NAME);
    printf(" 目前叫號     : %u\n", s.current_called);
    printf(" 最後發出號碼 : %u\n", s.last_issued);
    printf(" 等待人數     : %u / %u\n", s.waiting_count, (unsigned)QUEUE_CAPACITY);
    printf("---------------------------------------------\n");
    printf(" 總請求數     : %llu（%.1f 次/秒，啟動 %.1f 秒）\n",
           (unsigned long long)st.total_requests,
           up > 0 ? st.total_requests / up : 0.0, up);
    printf(" 取號 / 查詢 / 叫號 : %llu / %llu / %llu\n",
           (unsigned long long)st.take_count,
           (unsigned long long)st.query_count,
           (unsigned long long)st.call_count);
    printf(" 客滿拒絕 / 空叫號  : %llu / %llu\n",
           (unsigned long long)st.rejected_full,
           (unsigned long long)st.call_empty);
    printf(" 平均等待 / 最長等待: %.3f ms / %.3f ms\n",
           st.call_count ? st.total_wait_ns / 1e6 / st.call_count : 0.0,
           st.max_wait_ns / 1e6);
    printf(" Lock 復原次數      : %llu\n", (unsigned long long)st.lock_recoveries);
    printf(" 各 Worker 處理數   :");
    for (int i = 0; i < QUEUE_MAX_WORKERS; i++)
        if (st.per_worker[i])
            printf(" W%d=%llu", i, (unsigned long long)st.per_worker[i]);
    printf("\n\n");
    fflush(stdout);
}

int main(int argc, char **argv)
{
    int once = (argc > 1 && strcmp(argv[1], "-1") == 0);

    int rc = queue_shm_attach();
    if (rc != QUEUE_OK) {
        fprintf(stderr, "attach 失敗：%s（Server 是否已啟動？）\n", queue_strerror(rc));
        return 1;
    }

    signal(SIGINT, on_sigint);
    do {
        print_once();
        if (!once)
            sleep(1);
    } while (!once && !g_stop);

    queue_shm_detach();   /* 只解除映射，不會刪除 Server 的共享記憶體 */
    return 0;
}
