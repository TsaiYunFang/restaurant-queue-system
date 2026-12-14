# 使用方式（在 Ubuntu／WSL 的專案根目錄執行）
#   make                                    建置 Server、Client、壓測程式與共用函式庫
#   make bin/server                         只建置 Server 與其依賴
#   ./bin/server 9000                       在第一個終端機啟動 Server，按 Ctrl+C 關閉
#   ./bin/client 127.0.0.1 9000             在第二個終端機啟動 Client
#   ./bin/stress_test 127.0.0.1 9000 100    對剛啟動的 Server 跑 100 條連線壓測
#   ./bin/test_server_faults 127.0.0.1 9000         對執行中的 Server 測試錯誤封包與斷線處理
#   make -f queue/queue.mk queue-test       單獨建置並執行 Queue 測試
#   make common-test                        建置並執行共用協定測試
#   make clean                              清除建置產物
# test_server_faults 需要先啟動 Server；Queue 測試可單獨執行。

# GCC 編譯、連結程式，ar 將共用物件檔打包成靜態函式庫。
CC = gcc
AR ?= ar

# 啟用需要的 POSIX 介面，並指定 header 搜尋路徑、C11、警告及 pthread 選項。
PROJECT_CPPFLAGS = -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -Icommon -Iqueue
PROJECT_CFLAGS = -std=c11 -Wall -Wextra -pthread

# 各模組的物件檔放在 build/ 下，目錄結構對應原始碼。
COMMON_OBJECTS = build/common/protocol.o build/common/crc32.o build/common/socket_utils.o
QUEUE_OBJECTS = build/queue/queue.o
SERVER_OBJECTS = build/server/server.o build/server/worker.o build/server/server_log.o
CLIENT_OBJECTS = build/client/client.o
STRESS_OBJECTS = build/tests/test_stress.o
SERVER_FAULT_OBJECTS = build/tests/test_server_faults.o
OBJECTS = $(COMMON_OBJECTS) $(QUEUE_OBJECTS) $(SERVER_OBJECTS) $(CLIENT_OBJECTS) $(STRESS_OBJECTS) $(SERVER_FAULT_OBJECTS) build/tests/test_protocol.o

# 預設的 make 會建置執行檔和共用靜態函式庫。all 和 clean 都是操作名稱。
.PHONY: all clean common-test
all: bin/server bin/client bin/stress_test bin/test_server_faults lib/libcommon.a

# 執行檔共用協定函式庫。Server 另外連結 Queue，Server 和異常測試保留 librt 連結選項。
bin/server: $(SERVER_OBJECTS) $(QUEUE_OBJECTS) lib/libcommon.a
bin/server: LDLIBS += -lrt
bin/client: $(CLIENT_OBJECTS) lib/libcommon.a
bin/stress_test: $(STRESS_OBJECTS) lib/libcommon.a
bin/test_server_faults: $(SERVER_FAULT_OBJECTS) lib/libcommon.a
bin/test_server_faults: LDLIBS += -lrt

# $@ 是執行檔路徑，$(@D) 是其目錄，$^ 依序列出物件檔和函式庫。
bin/server bin/client bin/stress_test bin/test_server_faults build/test_protocol:
	@mkdir -p $(@D)
	$(CC) $(LDFLAGS) -pthread -o $@ $^ $(LDLIBS)

build/test_protocol: build/tests/test_protocol.o lib/libcommon.a
common-test: build/test_protocol
	./build/test_protocol

lib/libcommon.a: $(COMMON_OBJECTS)
	@mkdir -p $(@D)
	$(AR) rcs $@ $^

# $< 是原始碼。-MMD 產生專案 header 的 .d 相依檔，-MP 避免舊相依檔因 header 移除而中斷建置。
build/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(PROJECT_CPPFLAGS) $(CFLAGS) $(PROJECT_CFLAGS) -MMD -MP -c $< -o $@

# 移除編譯產物，供完整重建使用。
clean:
	$(RM) -r build
	$(RM) bin/server bin/client bin/stress_test bin/test_server_faults lib/libcommon.a

# 讀取現有相依檔，header 變更時重新編譯受影響的物件檔。第一次建置可略過尚未產生的 .d。
-include $(OBJECTS:.o=.d)
