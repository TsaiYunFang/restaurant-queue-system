/*
 * queue.h — 餐廳排隊系統：排隊邏輯 + Shared Memory + Lock 模組（C 組）
 *
 * 使用方式（給 Server / Worker）：
 *   1. Master 在 fork Worker 之前呼叫 queue_shm_create()
 *   2. Worker 直接呼叫 queue_take_ticket / queue_query / queue_call_next
 *      （fork 出來的子行程會繼承 mmap，不需要 attach）
 *   3. Master 在所有 Worker 結束後呼叫 queue_shm_destroy()
 *
 * 注意：
 *   - 不可在 signal handler 中呼叫任何 queue_* 函式。
 *   - 連結時需要 -pthread -lrt
 */
#ifndef QUEUE_H
#define QUEUE_H

#include <stdint.h>
#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ===================== 常數 ===================== */

#ifndef QUEUE_SHM_NAME
#define QUEUE_SHM_NAME     "/restaurant_queue"   /* 出現在 /dev/shm/restaurant_queue */
#endif

#ifndef QUEUE_CAPACITY
#define QUEUE_CAPACITY     4096u                 /* 環狀佇列容量（同時等待最大人數） */
#endif

#define QUEUE_MAX_WORKERS  64                    /* 統計用：worker_id 範圍 [0, 64) */
#define QUEUE_MAGIC        0x51554555u           /* "QUEU" */

/* ===================== 回傳碼 ===================== */

typedef enum {
    QUEUE_OK           =  0,
    QUEUE_ERR_FULL     = -1,  /* 佇列已滿，無法取號 */
    QUEUE_ERR_EMPTY    = -2,  /* 無人等待，無法叫號 */
    QUEUE_ERR_INVALID  = -3,  /* 參數錯誤（NULL、worker_id 超出範圍） */
    QUEUE_ERR_NOT_INIT = -4,  /* 尚未 create/attach，或 magic 不符 */
    QUEUE_ERR_SYS      = -5,  /* 系統呼叫失敗，細節看 errno */
    QUEUE_ERR_LOCK     = -6,  /* mutex 不可復原（ENOTRECOVERABLE） */
    QUEUE_ERR_LIMIT    = -7   /* 號碼或網路回應的請求計數已達上限 */
} queue_err_t;

/* ===================== 共享記憶體資料結構 ===================== */

typedef struct {
    uint32_t ticket_no;      /* 號碼（從 1 開始） */
    uint32_t taken_by;       /* 由哪個 worker 發出 */
    int64_t  take_time_ns;   /* 取號時間（CLOCK_MONOTONIC, ns） */
} queue_ticket_t;

typedef struct {
    uint64_t total_requests;                 /* 取號+查詢+叫號 總請求數 */
    uint64_t take_count;                     /* 成功取號次數 */
    uint64_t query_count;                    /* 查詢次數 */
    uint64_t call_count;                     /* 成功叫號次數 */
    uint64_t rejected_full;                  /* 佇列滿被拒絕的取號次數 */
    uint64_t call_empty;                     /* 叫號時無人等待的次數 */
    uint64_t lock_recoveries;                /* 從 EOWNERDEAD 復原次數 */
    int64_t  total_wait_ns;                  /* 已叫號客人的等待時間總和 */
    int64_t  max_wait_ns;                    /* 最長等待時間 */
    int64_t  uptime_ns;                      /* queue_get_stats 時填入：建立至今經過時間 */
    uint64_t per_worker[QUEUE_MAX_WORKERS];  /* 各 Worker 處理請求數 */
} queue_stats_t;

typedef struct {
    uint32_t        magic;
    uint32_t        capacity;
    pthread_mutex_t lock;            /* PROCESS_SHARED + ROBUST */

    /* ---- 排隊狀態（唯一真實來源，受 lock 保護） ----
     * 等待中號碼 = current_called+1 .. next_ticket-1
     * 號碼 n 存在 ring[n % capacity]                   */
    uint32_t        next_ticket;     /* 下一張要發的號碼，初始 1 */
    uint32_t        current_called;  /* 最後叫到的號碼，初始 0 */

    queue_ticket_t  ring[QUEUE_CAPACITY];
    queue_stats_t   stats;
    int64_t         start_time_ns;
} queue_shm_t;

/* ===================== 業務操作的輸出 ===================== */

typedef struct {
    uint32_t ticket_no;      /* 拿到的號碼 */
    uint32_t waiting_ahead;  /* 前面還有幾人 */
} queue_take_result_t;

typedef enum {
    TICKET_NONE = 0,     /* 未指定號碼（只查整體狀態） */
    TICKET_WAITING,      /* 等待中 */
    TICKET_CALLED,       /* 已叫過 */
    TICKET_NOT_ISSUED    /* 尚未發出 */
} queue_ticket_state_t;

typedef struct {
    uint32_t current_called;     /* 目前叫到幾號（0 = 尚未叫號） */
    uint32_t last_issued;        /* 最後發出的號碼 */
    uint32_t waiting_count;      /* 目前等待人數 */
    queue_ticket_state_t state;  /* 指定號碼的狀態 */
    uint32_t ahead;              /* 指定號碼前面還有幾人（僅 WAITING） */
} queue_status_t;

typedef struct {
    uint32_t ticket_no;      /* 叫到的號碼 */
    uint32_t remaining;      /* 叫號後還有幾人等待 */
    int64_t  waited_ns;      /* 這位客人實際等了多久 */
} queue_call_result_t;

/* ===================== 生命週期 ===================== */

/* Master 在 fork 前呼叫一次。會先清除上次異常結束遺留的同名物件。 */
int  queue_shm_create(void);

/* 獨立行程（例如監看工具）連上已存在的共享記憶體。fork 的 Worker 不需要。 */
int  queue_shm_attach(void);

/* 解除映射（不刪除共享記憶體）。 */
void queue_shm_detach(void);

/* Master 在所有 Worker 結束後呼叫：destroy mutex、munmap、shm_unlink。
 * 可重複呼叫。若由非建立者行程（例如 Worker）呼叫，只會 detach，不會刪除。 */
int  queue_shm_destroy(void);

/* ===================== 業務操作 ===================== */

/*
 * 用途：取下一張號碼牌並記錄這次請求。
 * worker_id：取號所屬的統計欄位索引，範圍為 0 到 QUEUE_MAX_WORKERS - 1。
 * out：輸出參數，成功時填入新號碼與前方等待人數。
 * 回傳值：QUEUE_OK 成功，失敗時回傳 queue_err_t，例如佇列已滿或號碼耗盡。
 */
int queue_take_ticket(int worker_id, queue_take_result_t *out);

/* 查詢：ticket_no == 0 只查整體狀態；否則同時回傳該號碼狀態 */
int queue_query(int worker_id, uint32_t ticket_no, queue_status_t *out);

/*
 * 用途：叫下一號並記錄這次請求與已叫號客人的等待時間。
 * worker_id：叫號所屬的統計欄位索引，範圍為 0 到 QUEUE_MAX_WORKERS - 1。
 * out：輸出參數，成功時填入叫到的號碼、剩餘人數與等待時間。
 * 回傳值：QUEUE_OK 成功，QUEUE_ERR_EMPTY 表示無人等待，其餘錯誤見 queue_err_t。
 */
int queue_call_next(int worker_id, queue_call_result_t *out);

/* 取得統計快照（status 可為 NULL）。不計入 total_requests。 */
int queue_get_stats(queue_stats_t *out, queue_status_t *status);

typedef enum {
    QUEUE_REQUEST_UNKNOWN,
    QUEUE_REQUEST_TAKE,
    QUEUE_REQUEST_QUERY,
    QUEUE_REQUEST_CALL,
    QUEUE_REQUEST_STATS
} queue_request_kind_t;

typedef struct {
    uint32_t ticket;
    uint32_t current;
    uint32_t waiting;
    uint32_t total_requests;
} queue_request_result_t;

/*
 * 用途：在同一次持鎖期間計入一個網路請求、執行操作並取得回應快照。
 * worker_id：統計欄位索引，範圍為 0 到 QUEUE_MAX_WORKERS - 1。
 * kind：已由 Server 驗證封包後判定的操作，未知指令傳入 QUEUE_REQUEST_UNKNOWN。
 * out：輸出參數，成功時填入回應快照，未使用的 ticket 填 0。
 * 回傳值：QUEUE_OK 成功，其餘為 queue_err_t 的錯誤碼。
 */
int queue_process_request(int worker_id, queue_request_kind_t kind,
                          queue_request_result_t *out);

/* ===================== 工具 ===================== */

const char *queue_strerror(int err);

/* 測試／除錯用：取得共享記憶體指標（正式程式請勿直接修改內容） */
queue_shm_t *queue_debug_shm(void);

#ifdef __cplusplus
}
#endif

#endif /* QUEUE_H */
