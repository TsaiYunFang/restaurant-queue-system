#ifndef RESTAURANT_SERVER_LOG_H
#define RESTAURANT_SERVER_LOG_H

/*
 * 用途：以 Server 執行環境的時區輸出一行帶時間戳的日誌。
 * format：printf 格式字串。其餘參數：格式字串對應的資料。
 * 回傳值：無。
 */
void server_log(const char *format, ...);

#endif
