#ifndef RESTAURANT_WORKER_H
#define RESTAURANT_WORKER_H

#include "queue.h"

/*
 * 用途：讀取並處理一個請求，依封包狀態決定是否傳送回應。
 * client_fd：已連線的 TCP socket，由呼叫端負責關閉。
 * state：master 在 fork 前建立的共用排隊狀態。
 * 回傳值：0 表示回應已送出或應直接關閉連線，-1 表示送出回應失敗。
 */
int worker_handle_request(int client_fd, QueueState *state);

#endif
