#ifndef RESTAURANT_WORKER_H
#define RESTAURANT_WORKER_H

/*
 * 用途：讀取並處理一個請求，依封包狀態決定是否傳送回應。
 * client_fd：已連線的 TCP socket，由呼叫端負責關閉。
 * 呼叫前需由 master 建立共用排隊狀態，Worker 透過 fork 繼承映射。
 * 回傳值：0 表示回應已送出或應直接關閉連線，-1 表示送出回應失敗。
 */
int worker_handle_request(int client_fd);

#endif
