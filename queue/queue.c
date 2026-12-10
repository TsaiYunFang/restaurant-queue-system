/*
 * queue.c — 餐廳排隊系統：排隊邏輯 + Shared Memory + Lock 模組（C 組）
 *
 * 設計重點：
 *   - POSIX shm_open + mmap 建立共享記憶體，所有 Worker 共用同一份 queue_shm_t
 *   - pthread mutex（PTHREAD_PROCESS_SHARED + PTHREAD_MUTEX_ROBUST）保護所有欄位
 *   - 環狀佇列：號碼 n 存在 ring[n % capacity]，整個佇列狀態只由
 *     next_ticket 與 current_called 兩個整數決定
 *   - 每個操作「最後一步才更新計數器（提交點）」，Worker 中途死掉也不會破壞佇列
 *
 * 編譯 -DQUEUE_NO_LOCK 可關閉鎖（僅供對照實驗，證明 Lock 的必要性）。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "queue.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* 本行程看到的共享記憶體（fork 後子行程會繼承） */
static queue_shm_t *g_shm = NULL;
/* 建立共享記憶體的行程 pid；只有它能真正 destroy */
static pid_t g_creator_pid = 0;

/* ===================== 內部工具 ===================== */

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static inline uint32_t waiting_count_locked(const queue_shm_t *s)
{
    return s->next_ticket - 1u - s->current_called;
}

static int check_ready(void)
{
    if (g_shm == NULL || g_shm->magic != QUEUE_MAGIC)
        return QUEUE_ERR_NOT_INIT;
    return QUEUE_OK;
}

static int check_worker(int worker_id)
{
    return (worker_id >= 0 && worker_id < QUEUE_MAX_WORKERS) ? QUEUE_OK
                                                             : QUEUE_ERR_INVALID;
}

#ifndef QUEUE_NO_LOCK
/* 前一個持鎖行程死掉後，檢查並修復不變式：
 *   1 <= next_ticket
 *   current_called < next_ticket
 *   next_ticket - 1 - current_called <= capacity
 * 因為所有操作都是「最後才更新計數器」，正常情況下不變式不會被破壞，
 * 這裡只是保險。 */
static void repair_locked(queue_shm_t *s)
{
    if (s->next_ticket == 0)
        s->next_ticket = 1;
    if (s->current_called >= s->next_ticket)
        s->current_called = s->next_ticket - 1u;
    if (waiting_count_locked(s) > s->capacity)
        s->current_called = s->next_ticket - 1u - s->capacity;
}
#endif

static int queue_lock(void)
{
#ifdef QUEUE_NO_LOCK
    return QUEUE_OK;
#else
    int rc = pthread_mutex_lock(&g_shm->lock);
    if (rc == 0)
        return QUEUE_OK;
    if (rc == EOWNERDEAD) {
        /* 上一個持鎖的 Worker 當掉了：修復後標記 mutex 為一致狀態 */
        repair_locked(g_shm);
        g_shm->stats.lock_recoveries++;
        pthread_mutex_consistent(&g_shm->lock);
        return QUEUE_OK;
    }
    if (rc == ENOTRECOVERABLE)
        return QUEUE_ERR_LOCK;
    errno = rc;
    return QUEUE_ERR_SYS;
#endif
}

static void queue_unlock(void)
{
#ifndef QUEUE_NO_LOCK
    pthread_mutex_unlock(&g_shm->lock);
#endif
}

/* ===================== 生命週期 ===================== */

int queue_shm_create(void)
{
    if (g_shm != NULL)
        return QUEUE_OK;   /* 已建立 */

    /* 清掉上次異常結束（例如 kill -9）遺留的物件 */
    shm_unlink(QUEUE_SHM_NAME);

    int fd = shm_open(QUEUE_SHM_NAME, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0)
        return QUEUE_ERR_SYS;

    if (ftruncate(fd, (off_t)sizeof(queue_shm_t)) < 0) {
        int e = errno;
        close(fd);
        shm_unlink(QUEUE_SHM_NAME);
        errno = e;
        return QUEUE_ERR_SYS;
    }

    void *p = mmap(NULL, sizeof(queue_shm_t), PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
    int e = errno;
    close(fd);   /* mmap 之後 fd 就不需要了 */
    if (p == MAP_FAILED) {
        shm_unlink(QUEUE_SHM_NAME);
        errno = e;
        return QUEUE_ERR_SYS;
    }

    queue_shm_t *s = (queue_shm_t *)p;
    memset(s, 0, sizeof(*s));   /* ftruncate 已清零，這裡再保險一次 */

    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
    int rc = pthread_mutex_init(&s->lock, &attr);
    pthread_mutexattr_destroy(&attr);
    if (rc != 0) {
        munmap(p, sizeof(queue_shm_t));
        shm_unlink(QUEUE_SHM_NAME);
        errno = rc;
        return QUEUE_ERR_SYS;
    }

    s->capacity       = QUEUE_CAPACITY;
    s->next_ticket    = 1;
    s->current_called = 0;
    s->start_time_ns  = now_ns();

    __sync_synchronize();          /* 確保以上初始化先完成 */
    s->magic = QUEUE_MAGIC;        /* 最後才寫 magic，代表「初始化完成」 */

    g_shm = s;
    g_creator_pid = getpid();
    return QUEUE_OK;
}

int queue_shm_attach(void)
{
    if (g_shm != NULL)
        return QUEUE_OK;

    int fd = shm_open(QUEUE_SHM_NAME, O_RDWR, 0);
    if (fd < 0)
        return (errno == ENOENT) ? QUEUE_ERR_NOT_INIT : QUEUE_ERR_SYS;

    struct stat st;
    if (fstat(fd, &st) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return QUEUE_ERR_SYS;
    }
    if ((size_t)st.st_size < sizeof(queue_shm_t)) {
        close(fd);
        return QUEUE_ERR_NOT_INIT;   /* 大小不符：不是同版本的佇列 */
    }

    void *p = mmap(NULL, sizeof(queue_shm_t), PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
    int e = errno;
    close(fd);
    if (p == MAP_FAILED) {
        errno = e;
        return QUEUE_ERR_SYS;
    }

    queue_shm_t *s = (queue_shm_t *)p;
    if (s->magic != QUEUE_MAGIC || s->capacity != QUEUE_CAPACITY) {
        munmap(p, sizeof(queue_shm_t));
        return QUEUE_ERR_NOT_INIT;
    }

    g_shm = s;
    g_creator_pid = 0;   /* attach 的行程不是建立者 */
    return QUEUE_OK;
}

void queue_shm_detach(void)
{
    if (g_shm != NULL) {
        munmap(g_shm, sizeof(queue_shm_t));
        g_shm = NULL;
    }
}

int queue_shm_destroy(void)
{
    /* 非建立者（Worker、attach 的工具）只解除映射，不刪除 */
    if (g_creator_pid != getpid()) {
        queue_shm_detach();
        return QUEUE_OK;
    }

    if (g_shm != NULL) {
        g_shm->magic = 0;                      /* 讓之後的 attach 失敗 */
        pthread_mutex_destroy(&g_shm->lock);
        queue_shm_detach();
    }

    g_creator_pid = 0;
    if (shm_unlink(QUEUE_SHM_NAME) < 0 && errno != ENOENT)
        return QUEUE_ERR_SYS;
    return QUEUE_OK;
}

/* ===================== 業務操作 ===================== */

/*
 * 用途：在持鎖時發出下一張號碼牌。
 * worker_id：取號所屬的統計欄位索引。
 * out：輸出參數，成功時填入號碼與前方人數。
 * 回傳值：QUEUE_OK 成功，QUEUE_ERR_FULL 佇列已滿，QUEUE_ERR_LIMIT 號碼耗盡。
 */
static int take_ticket_locked(int worker_id, queue_take_result_t *out)
{
    queue_shm_t *s = g_shm;
    if (waiting_count_locked(s) >= s->capacity) {
        s->stats.rejected_full++;
        return QUEUE_ERR_FULL;
    }
    /* 保留下一個可表示的號碼，避免遞增後回繞為 0。 */
    if (s->next_ticket == UINT32_MAX)
        return QUEUE_ERR_LIMIT;

    uint32_t n = s->next_ticket;
    queue_ticket_t *t = &s->ring[n % s->capacity];
    t->ticket_no    = n;
    t->taken_by     = (uint32_t)worker_id;
    t->take_time_ns = now_ns();

    /* 號碼牌寫完才推進 next_ticket，讓等待區間包含這張號碼牌。 */
    s->next_ticket = n + 1u;

    s->stats.take_count++;
    out->ticket_no     = n;
    out->waiting_ahead = n - 1u - s->current_called;

    return QUEUE_OK;
}

int queue_take_ticket(int worker_id, queue_take_result_t *out)
{
    int rc;
    if (out == NULL || check_worker(worker_id) != QUEUE_OK)
        return QUEUE_ERR_INVALID;
    if ((rc = check_ready()) != QUEUE_OK)
        return rc;
    if ((rc = queue_lock()) != QUEUE_OK)
        return rc;

    g_shm->stats.total_requests++;
    g_shm->stats.per_worker[worker_id]++;
    rc = take_ticket_locked(worker_id, out);
    queue_unlock();
    return rc;
}

static void fill_status_locked(const queue_shm_t *s, uint32_t ticket_no,
                               queue_status_t *out)
{
    out->current_called = s->current_called;
    out->last_issued    = s->next_ticket - 1u;
    out->waiting_count  = waiting_count_locked(s);
    out->ahead          = 0;

    if (ticket_no == 0) {
        out->state = TICKET_NONE;
    } else if (ticket_no <= s->current_called) {
        out->state = TICKET_CALLED;
    } else if (ticket_no < s->next_ticket) {
        out->state = TICKET_WAITING;
        out->ahead = ticket_no - s->current_called - 1u;
    } else {
        out->state = TICKET_NOT_ISSUED;
    }
}

int queue_query(int worker_id, uint32_t ticket_no, queue_status_t *out)
{
    int rc;
    if (out == NULL || check_worker(worker_id) != QUEUE_OK)
        return QUEUE_ERR_INVALID;
    if ((rc = check_ready()) != QUEUE_OK)
        return rc;
    if ((rc = queue_lock()) != QUEUE_OK)
        return rc;

    queue_shm_t *s = g_shm;
    s->stats.total_requests++;
    s->stats.per_worker[worker_id]++;
    s->stats.query_count++;

    fill_status_locked(s, ticket_no, out);

    queue_unlock();
    return QUEUE_OK;
}

/*
 * 用途：在持鎖時叫下一號並更新等待時間統計。
 * out：輸出參數，成功時填入叫到的號碼、剩餘人數與等待時間。
 * 回傳值：QUEUE_OK 成功，QUEUE_ERR_EMPTY 表示無人等待。
 */
static int call_next_locked(queue_call_result_t *out)
{
    queue_shm_t *s = g_shm;
    if (waiting_count_locked(s) == 0) {
        s->stats.call_empty++;
        return QUEUE_ERR_EMPTY;
    }

    uint32_t n = s->current_called + 1u;
    const queue_ticket_t *t = &s->ring[n % s->capacity];
    int64_t waited = now_ns() - t->take_time_ns;
    if (waited < 0)
        waited = 0;

    /* 取得號碼牌的等待時間後，才推進目前叫號。 */
    s->current_called = n;

    s->stats.call_count++;
    s->stats.total_wait_ns += waited;
    if (waited > s->stats.max_wait_ns)
        s->stats.max_wait_ns = waited;

    out->ticket_no = n;
    out->remaining = waiting_count_locked(s);
    out->waited_ns = waited;

    return QUEUE_OK;
}

int queue_call_next(int worker_id, queue_call_result_t *out)
{
    int rc;
    if (out == NULL || check_worker(worker_id) != QUEUE_OK)
        return QUEUE_ERR_INVALID;
    if ((rc = check_ready()) != QUEUE_OK)
        return rc;
    if ((rc = queue_lock()) != QUEUE_OK)
        return rc;

    g_shm->stats.total_requests++;
    g_shm->stats.per_worker[worker_id]++;
    rc = call_next_locked(out);
    queue_unlock();
    return rc;
}

int queue_get_stats(queue_stats_t *out, queue_status_t *status)
{
    int rc;
    if (out == NULL)
        return QUEUE_ERR_INVALID;
    if ((rc = check_ready()) != QUEUE_OK)
        return rc;
    if ((rc = queue_lock()) != QUEUE_OK)
        return rc;

    *out = g_shm->stats;
    out->uptime_ns = now_ns() - g_shm->start_time_ns;
    if (status != NULL)
        fill_status_locked(g_shm, 0, status);

    queue_unlock();
    return QUEUE_OK;
}

int queue_process_request(int worker_id, queue_request_kind_t kind,
                          queue_request_result_t *out)
{
    int rc;
    if (out == NULL || check_worker(worker_id) != QUEUE_OK)
        return QUEUE_ERR_INVALID;
    if ((rc = check_ready()) != QUEUE_OK)
        return rc;
    if ((rc = queue_lock()) != QUEUE_OK)
        return rc;

    queue_shm_t *s = g_shm;
    /* 共享統計用 uint64_t，網路回應只有 uint32_t，先檢查才累加。 */
    if (s->stats.total_requests >= UINT32_MAX) {
        queue_unlock();
        return QUEUE_ERR_LIMIT;
    }

    /* 通過驗證且未達計數上限的請求在這裡計一次，包含統計、未知指令及空隊列叫號。 */
    s->stats.total_requests++;
    s->stats.per_worker[worker_id]++;
    uint32_t ticket = 0;
    switch (kind) {
    case QUEUE_REQUEST_TAKE: {
        queue_take_result_t taken = {0};
        rc = take_ticket_locked(worker_id, &taken);
        ticket = taken.ticket_no;
        break;
    }
    case QUEUE_REQUEST_QUERY:
        s->stats.query_count++;
        break;
    case QUEUE_REQUEST_CALL: {
        queue_call_result_t called = {0};
        rc = call_next_locked(&called);
        ticket = called.ticket_no;
        break;
    }
    case QUEUE_REQUEST_STATS:
        break;
    default:
        rc = QUEUE_ERR_INVALID;
        break;
    }

    /* 在解鎖前複製這次操作的結果，讓回應欄位來自同一份狀態。 */
    if (rc == QUEUE_OK) {
        *out = (queue_request_result_t){
            .ticket = ticket,
            .current = s->current_called,
            .waiting = waiting_count_locked(s),
            .total_requests = (uint32_t)s->stats.total_requests
        };
    }
    queue_unlock();
    return rc;
}

/* ===================== 工具 ===================== */

const char *queue_strerror(int err)
{
    switch (err) {
    case QUEUE_OK:           return "OK";
    case QUEUE_ERR_FULL:     return "queue is full";
    case QUEUE_ERR_EMPTY:    return "no one is waiting";
    case QUEUE_ERR_INVALID:  return "invalid argument";
    case QUEUE_ERR_NOT_INIT: return "queue not initialized";
    case QUEUE_ERR_SYS:      return "system call failed";
    case QUEUE_ERR_LOCK:     return "lock not recoverable";
    case QUEUE_ERR_LIMIT:    return "queue counter limit reached";
    default:                 return "unknown error";
    }
}

queue_shm_t *queue_debug_shm(void)
{
    return g_shm;
}
