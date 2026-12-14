/*
 * tests/test_server_faults.c — 錯誤封包系統測試（D 負責）
 *
 * 對正在執行的 Server 測試 CRC、opcode、長度、截斷、斷線及後續服務。
 * 用法：./bin/test_server_faults <host> <port>
 * 回傳值：0 = 全部通過，1 = 有失敗
 */
#include "protocol.h"
#include "crc32.h"
#include "socket_utils.h"

#include <errno.h>
#include <netdb.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

enum {
    CLIENT_TIMEOUT_SEC = 8,
    MAX_BODY_SIZE = 32,
    RC_CONNECT_FAIL = -9,
    RC_CLOSE_ERROR = -1,
    RC_CLOSE_EOF = 0,
    RC_CLOSE_DATA = 1
};

static const char *g_host;
static const char *g_port;
static int g_failed;

/* 用途：把協定狀態碼轉成測試輸出使用的名稱。
 * status：Server 回應中的狀態碼。回傳值：對應名稱，未知狀態回傳「?」。 */
static const char *status_name(uint32_t status)
{
    switch (status) {
    case ST_OK:             return "OK";
    case ST_EMPTY:          return "EMPTY";
    case ST_BAD_OPCODE:     return "BAD_OPCODE";
    case ST_BAD_CRC:        return "BAD_CRC";
    case ST_BAD_LENGTH:     return "BAD_LENGTH";
    case ST_INTERNAL_ERROR: return "INTERNAL_ERROR";
    default:                return "?";
    }
}

/* 用途：讀取單調時鐘，供測量等待時間使用。
 * 參數：無。回傳值：以秒為單位的時間，失敗回傳 -1。 */
static double now_sec(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == -1)
        return -1.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* 用途：連線至命令列指定的 Server，並設定 socket 收送逾時。
 * 參數：無。回傳值：成功時為 socket fd，由呼叫端負責關閉。失敗回傳 -1。 */
static int connect_server(void)
{
    struct addrinfo hints, *res, *p;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(g_host, g_port, &hints, &res) != 0)
        return -1;

    int fd = -1;
    for (p = res; p != NULL; p = p->ai_next) {
        fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0)
            continue;

        /* 測試端的逾時比 Server 長，才能觀察 Server 是否先主動關線。 */
        struct timeval timeout = {CLIENT_TIMEOUT_SEC, 0};
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == -1 ||
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) == -1 ||
            connect(fd, p->ai_addr, p->ai_addrlen) == -1) {
            close(fd);
            fd = -1;
            continue;
        }
        break;
    }
    freeaddrinfo(res);
    return fd;
}

/* 用途：將 32 位元整數以 big-endian 寫入緩衝區。
 * p：至少可寫入 4 個位元組的輸出位置。value：要寫入的值。回傳值：無。 */
static void put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

/* 用途：組出協定測試用封包，供正常和異常案例使用。
 * out：輸出緩衝區，至少可容納 10 + real_body 個位元組。
 * opcode：協定指令。body_len：標頭宣告的資料長度。
 * body：資料內容，real_body 為 0 時可傳 NULL。real_body：實際附帶的資料長度。
 * crc_xor：測試用的 CRC 調整值，0 表示保留正常結果。
 * 回傳值：封包總長度，資料長度或指標無效時回傳 0。 */
static size_t build_packet(uint8_t *out, uint16_t opcode, uint32_t body_len,
                           const uint8_t *body, size_t real_body, uint32_t crc_xor)
{
    uint8_t prefix[6 + MAX_BODY_SIZE];
    if (real_body > MAX_BODY_SIZE || (real_body > 0 && body == NULL))
        return 0;

    put32(prefix, body_len);
    prefix[4] = (uint8_t)(opcode >> 8);
    prefix[5] = (uint8_t)opcode;
    if (real_body > 0)
        memcpy(prefix + 6, body, real_body);

    /* CRC 計算涵蓋標頭前 6 個位元組及實際資料，略過 CRC 欄位。 */
    uint32_t crc = crc32_update(0, prefix, 6);
    if (real_body > 0)
        crc = crc32_update(crc, prefix + 6, real_body);
    crc ^= crc_xor;

    memcpy(out, prefix, 6);
    put32(out + 6, crc);
    if (real_body > 0)
        memcpy(out + 10, prefix + 6, real_body);
    return 10 + real_body;
}

/* 用途：建立一條連線，送出測試封包、接收協定回應並關閉連線。
 * raw：要送出的封包。len：封包長度。opcode、reply：成功收件時填入的輸出參數。
 * 回傳值：0 表示收到格式有效的回應。連線失敗回傳 RC_CONNECT_FAIL，
 * 其他情況回傳共用函式庫的協定或 I/O 錯誤碼。 */
static int send_raw(const uint8_t *raw, size_t len, uint16_t *opcode,
                    QueueReply *reply)
{
    int fd = connect_server();
    if (fd < 0)
        return RC_CONNECT_FAIL;

    int rc = send_all(fd, raw, len);
    if (rc == 0)
        rc = recv_reply(fd, opcode, reply);
    close(fd);
    return rc;
}

/* 用途：觀察 Server 是否關線，以及從開始送出到收到結果花多久。
 * raw：要送出的資料。len：資料長度。elapsed：輸出參數，耗時以秒為單位。
 * 回傳值：RC_CLOSE_EOF 表示對端關線，RC_CLOSE_DATA 表示收到資料，
 * RC_CONNECT_FAIL 表示連線失敗，RC_CLOSE_ERROR 表示逾時或其他 I/O 錯誤。 */
static int send_and_wait_for_eof(const uint8_t *raw, size_t len, double *elapsed)
{
    int fd = connect_server();
    if (fd < 0) {
        *elapsed = 0.0;
        return RC_CONNECT_FAIL;
    }

    double start = now_sec();
    int result = RC_CLOSE_ERROR;
    if (start >= 0.0 && send_all(fd, raw, len) == 0) {
        uint8_t byte;
        ssize_t received;
        do {
            received = recv(fd, &byte, sizeof byte, 0);
        } while (received < 0 && errno == EINTR);

        /* 只有 recv 回傳 0 才代表對端關線，測試端逾時會保留為錯誤。 */
        if (received == 0)
            result = RC_CLOSE_EOF;
        else if (received > 0)
            result = RC_CLOSE_DATA;
    }

    double end = now_sec();
    *elapsed = (start >= 0.0 && end >= start) ? end - start : 0.0;
    close(fd);
    return result;
}

/* 用途：透過正常查詢確認 Server 可服務，並取得目前排隊狀態。
 * reply：輸出參數，成功時填入查詢結果。回傳值：收到正確的查詢回應為 true。 */
static bool query_state(QueueReply *reply)
{
    uint8_t raw[10];
    uint16_t opcode = 0;
    size_t len = build_packet(raw, OP_QUERY, 0, NULL, 0, 0);
    return len > 0 &&
           send_raw(raw, len, &opcode, reply) == 0 &&
           opcode == OP_QUERY &&
           reply->status == ST_OK;
}

/* 用途：印出單項結果並累計失敗數。
 * id：案例編號。passed：是否符合預期。detail：實際結果摘要。回傳值：無。 */
static void check(const char *id, bool passed, const char *detail)
{
    printf("[%s] %-58s %s\n", id, detail, passed ? "PASS" : "FAIL");
    if (!passed)
        g_failed++;
}

/* 用途：依序執行 F1–F7 後輸出整體結果。
 * argc：命令列引數數量。argv：引數陣列，包含主機和 port。
 * 回傳值：全部通過為 0，引數錯誤或有測試失敗為 1。 */
int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "用法：%s <host> <port>\n例：  %s 127.0.0.1 9000\n",
                argv[0], argv[0]);
        return 1;
    }
    g_host = argv[1];
    g_port = argv[2];
    signal(SIGPIPE, SIG_IGN);
    printf("Server fault tests -> %s:%s\n", g_host, g_port);

    /* 測試前先查詢，確認 Server 正在服務並保存排隊狀態供 F1 比對。 */
    QueueReply before, after, reply;
    if (!query_state(&before)) {
        fprintf(stderr, "無法連線或查詢失敗，請先啟動 ./bin/server %s\n", g_port);
        return 1;
    }

    uint8_t raw[64];
    char detail[160];
    uint16_t opcode = 0;
    size_t len;
    int rc;
    double elapsed;

    puts("\n=== Bad packets ===");

    /* F1：CRC 錯誤時應回覆 BAD_CRC，並沿用原 opcode。 */
    len = build_packet(raw, OP_TAKE, 0, NULL, 0, 1);
    rc = len > 0 ? send_raw(raw, len, &opcode, &reply) : -1;
    snprintf(detail, sizeof detail, "bad CRC: status=%u (%s), opcode=%u",
             rc == 0 ? reply.status : 0,
             rc == 0 ? status_name(reply.status) : "no valid reply", opcode);
    check("F1", rc == 0 && reply.status == ST_BAD_CRC && opcode == OP_TAKE, detail);

    /* 再用正常請求查詢，比對錯誤封包前後的目前叫號與等待人數。 */
    bool state_unchanged = query_state(&after) &&
                           after.current == before.current &&
                           after.waiting == before.waiting;
    snprintf(detail, sizeof detail, "bad CRC leaves current/waiting unchanged: %u/%u -> %u/%u",
             before.current, before.waiting,
             state_unchanged ? after.current : 0,
             state_unchanged ? after.waiting : 0);
    check("F1", state_unchanged, detail);

    /* F2：封包通過格式驗證，但 opcode 未定義時應回覆 BAD_OPCODE。 */
    len = build_packet(raw, 99, 0, NULL, 0, 0);
    rc = len > 0 ? send_raw(raw, len, &opcode, &reply) : -1;
    snprintf(detail, sizeof detail, "unknown opcode 99: status=%u (%s), opcode=%u",
             rc == 0 ? reply.status : 0,
             rc == 0 ? status_name(reply.status) : "no valid reply", opcode);
    check("F2", rc == 0 && reply.status == ST_BAD_OPCODE && opcode == 99, detail);

    /* F3：CRC 正確且長度未超過上限，但不符合請求格式，應回覆 BAD_LENGTH。 */
    const uint8_t four_bytes[4] = {0, 0, 0, 0};
    len = build_packet(raw, OP_QUERY, sizeof four_bytes, four_bytes,
                       sizeof four_bytes, 0);
    rc = len > 0 ? send_raw(raw, len, &opcode, &reply) : -1;
    snprintf(detail, sizeof detail, "body_len=4: status=%u (%s), opcode=%u",
             rc == 0 ? reply.status : 0,
             rc == 0 ? status_name(reply.status) : "no valid reply", opcode);
    check("F3", rc == 0 && reply.status == ST_BAD_LENGTH && opcode == OP_QUERY, detail);

    puts("\n=== Truncation & timeout ===");

    /* F4：宣告的長度超過上限時，Server 應直接關閉連線，測試端應讀到 EOF。 */
    len = build_packet(raw, OP_QUERY, 100000, NULL, 0, 0);
    rc = len > 0 ? send_and_wait_for_eof(raw, len, &elapsed) : RC_CLOSE_ERROR;
    snprintf(detail, sizeof detail, "body_len=100000: %s after %.2f s",
             rc == RC_CLOSE_EOF ? "EOF, no reply" :
             rc == RC_CLOSE_DATA ? "unexpected data" : "no orderly close",
             elapsed);
    check("F4", rc == RC_CLOSE_EOF && elapsed < 4.5, detail);

    /* F5：標頭未收完整且連線保持開啟時，Server 應等到接收逾時再關線。 */
    len = build_packet(raw, OP_TAKE, 0, NULL, 0, 0);
    rc = len > 0 ? send_and_wait_for_eof(raw, 5, &elapsed) : RC_CLOSE_ERROR;
    snprintf(detail, sizeof detail, "5-byte truncated header: %s after %.2f s",
             rc == RC_CLOSE_EOF ? "EOF" :
             rc == RC_CLOSE_DATA ? "unexpected data" : "no orderly close",
             elapsed);
    check("F5", rc == RC_CLOSE_EOF && elapsed >= 3.0 &&
                elapsed < CLIENT_TIMEOUT_SEC - 0.5, detail);

    /* F6：Client 連上後直接離開，下一條連線仍應能正常查詢。 */
    int fd = connect_server();
    if (fd >= 0)
        close(fd);
    bool still_serving = fd >= 0 && query_state(&after);
    check("F6", still_serving, "connect then close: server still accepts valid requests");

    puts("\n=== Post-fault check ===");

    /* F7：所有異常案例結束後，用正常取號確認 Server 仍能發號。 */
    len = build_packet(raw, OP_TAKE, 0, NULL, 0, 0);
    rc = len > 0 ? send_raw(raw, len, &opcode, &reply) : -1;
    snprintf(detail, sizeof detail, "valid TAKE after faults: status=%u (%s), ticket #%u",
             rc == 0 ? reply.status : 0,
             rc == 0 ? status_name(reply.status) : "no valid reply",
             rc == 0 ? reply.ticket : 0);
    check("F7", rc == 0 && reply.status == ST_OK && opcode == OP_TAKE, detail);

    if (g_failed == 0)
        printf("\nRESULT: PASS\n");
    else
        printf("\nRESULT: FAIL (%d)\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
