#include "worker.h"

#include "protocol.h"
#include "queue.h"
#include "server_log.h"

#include <inttypes.h>
#include <stdio.h>
#include <unistd.h>

/* docs/spec.md 定義的 recv_request 回傳碼。 */
enum {
    WORKER_RECV_BAD_CRC = -2,
    WORKER_RECV_BAD_LENGTH = -3
};

/*
 * 用途：將協定指令轉為排隊操作，執行後將結果轉為協定回應。
 * opcode：已通過封包驗證的網路指令。
 * operation：輸出參數，填入供日誌顯示的操作名稱。
 * 回傳值：已填好的 QueueReply。業務錯誤時只填 status。
 */
static QueueReply execute_request(uint16_t opcode, const char **operation)
{
    queue_request_kind_t kind;
    switch (opcode) {
    case OP_TAKE:  kind = QUEUE_REQUEST_TAKE;    *operation = "取號"; break;
    case OP_QUERY: kind = QUEUE_REQUEST_QUERY;   *operation = "查詢排隊"; break;
    case OP_CALL:  kind = QUEUE_REQUEST_CALL;    *operation = "叫號"; break;
    case OP_STATS: kind = QUEUE_REQUEST_STATS;   *operation = "查詢統計"; break;
    default:       kind = QUEUE_REQUEST_UNKNOWN; *operation = "未知指令"; break;
    }

    /* PID 映射到統計欄位，欄位數不限制同時連線數。 */
    int worker_id = (int)((unsigned long)getpid() % QUEUE_MAX_WORKERS);
    queue_request_result_t result;
    int rc = queue_process_request(worker_id, kind, &result);
    switch (rc) {
    case QUEUE_OK:
        return (QueueReply){
            .status = ST_OK,
            .ticket = result.ticket,
            .current = result.current,
            .waiting = result.waiting,
            .total_requests = result.total_requests
        };
    case QUEUE_ERR_EMPTY:
        return (QueueReply){.status = ST_EMPTY};
    case QUEUE_ERR_INVALID:
        return (QueueReply){.status = ST_BAD_OPCODE};
    default:
        return (QueueReply){.status = ST_INTERNAL_ERROR};
    }
}

/*
 * 用途：在 Worker 送出回應後，記錄一筆已驗證的請求與處理結果。
 * operation：操作名稱。
 * reply：Queue 回應。send_result：send_reply 的回傳值。
 * 回傳值：無。
 */
static void log_request(const char *operation, const QueueReply *reply, int send_result)
{
    const char *delivery = send_result == 0 ? "" : " | SEND FAIL";
    if (reply->status == ST_OK) {
        char ticket[sizeof(" | 號碼：#4294967295")] = "";
        if (reply->ticket != 0)
            snprintf(ticket, sizeof ticket, " | 號碼：#%02" PRIu32, reply->ticket);
        server_log("[指令] %s | OK%s | 等待：%" PRIu32
                   " 位 | 累計請求：%" PRIu32 "%s",
                   operation, ticket, reply->waiting, reply->total_requests, delivery);
        return;
    }

    const char *status = "伺服器內部錯誤";
    if (reply->status == ST_EMPTY) status = "目前無人等待";
    if (reply->status == ST_BAD_OPCODE) status = "不支援的指令";
    server_log("[指令] %s | FAIL | %s%s", operation, status, delivery);
}

int worker_handle_request(int client_fd)
{
    uint16_t opcode = 0;
    const char *operation = NULL;
    /* 錯誤回應只設定 status，其他欄位維持 0。 */
    QueueReply reply = {0};

    /* 驗證成功才交給 Queue，確保 CRC 或長度錯誤不會改變隊列或請求數。 */
    switch (recv_request(client_fd, &opcode)) {
    case 0:
        reply = execute_request(opcode, &operation);
        break;
    case WORKER_RECV_BAD_CRC:
        reply.status = ST_BAD_CRC;
        break;
    case WORKER_RECV_BAD_LENGTH:
        reply.status = ST_BAD_LENGTH;
        break;
    default:
        /* I/O 失敗、截斷或超長時，交由呼叫端直接關閉連線。 */
        return 0;
    }

    /* 沿用請求的 opcode，讓 Client 能檢查回應是否對應原指令。 */
    int result = send_reply(client_fd, opcode, &reply);
    if (operation != NULL) log_request(operation, &reply, result);
    return result;
}
