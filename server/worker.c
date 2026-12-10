#include "worker.h"

#include "protocol.h"
#include "queue.h"

#include <unistd.h>

/* docs/spec.md 定義的 recv_request 回傳碼。 */
enum {
    WORKER_RECV_BAD_CRC = -2,
    WORKER_RECV_BAD_LENGTH = -3
};

/*
 * 用途：將協定指令轉為排隊操作，執行後將結果轉為協定回應。
 * opcode：已通過封包驗證的網路指令。
 * 回傳值：已填好的 QueueReply。業務錯誤時只填 status。
 */
static QueueReply execute_request(uint16_t opcode)
{
    queue_request_kind_t kind;
    switch (opcode) {
    case OP_TAKE:  kind = QUEUE_REQUEST_TAKE; break;
    case OP_QUERY: kind = QUEUE_REQUEST_QUERY; break;
    case OP_CALL:  kind = QUEUE_REQUEST_CALL; break;
    case OP_STATS: kind = QUEUE_REQUEST_STATS; break;
    default:       kind = QUEUE_REQUEST_UNKNOWN; break;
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

int worker_handle_request(int client_fd)
{
    uint16_t opcode = 0;
    /* 錯誤回應只設定 status，其他欄位維持 0。 */
    QueueReply reply = {0};

    /* 驗證成功才交給 Queue，確保 CRC 或長度錯誤不會改變隊列或請求數。 */
    switch (recv_request(client_fd, &opcode)) {
    case 0:
        reply = execute_request(opcode);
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
    return send_reply(client_fd, opcode, &reply);
}
