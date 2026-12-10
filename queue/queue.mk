# queue.mk — 排隊與 IPC 模組（C 組）的建置規則
#
# 在專案根目錄執行：
#   make -f queue/queue.mk                     編譯 libqueue.a、測試程式、監看工具
#   make -f queue/queue.mk queue-test          執行測試 T1、T3～T6
#   make -f queue/queue.mk queue-test-nolock   執行無鎖對照組 T2
#   make -f queue/queue.mk queue-clean

CC      ?= gcc
CFLAGS  ?= -std=c11 -Wall -Wextra -O2 -g
QUEUE_CPPFLAGS := -Iqueue
QUEUE_LDLIBS   := -pthread -lrt

QUEUE_BUILD := build
QUEUE_LIB   := $(QUEUE_BUILD)/libqueue.a
QUEUE_OBJ   := $(QUEUE_BUILD)/queue.o
QUEUE_SRC   := queue/queue.c
QUEUE_HDR   := queue/queue.h

# 測試用：獨立的共享記憶體名稱（避免和執行中的 Server 衝突）與較大容量
QUEUE_TEST_FLAGS := -DQUEUE_SHM_NAME='"/restaurant_queue_test"' -DQUEUE_CAPACITY=131072u

.PHONY: queue-all queue-test queue-test-nolock queue-clean

queue-all: $(QUEUE_LIB) $(QUEUE_BUILD)/test_queue $(QUEUE_BUILD)/test_queue_nolock $(QUEUE_BUILD)/queue_monitor

$(QUEUE_BUILD):
	mkdir -p $@

$(QUEUE_OBJ): $(QUEUE_SRC) $(QUEUE_HDR) | $(QUEUE_BUILD)
	$(CC) $(CFLAGS) $(QUEUE_CPPFLAGS) -pthread -c $< -o $@

$(QUEUE_LIB): $(QUEUE_OBJ)
	ar rcs $@ $^

$(QUEUE_BUILD)/queue_monitor: tools/queue_monitor.c $(QUEUE_LIB)
	$(CC) $(CFLAGS) $(QUEUE_CPPFLAGS) $< $(QUEUE_LIB) $(QUEUE_LDLIBS) -o $@

# 測試程式直接連同 queue.c 一起編譯，才能套用測試用的巨集
$(QUEUE_BUILD)/test_queue: tests/test_queue.c $(QUEUE_SRC) $(QUEUE_HDR) | $(QUEUE_BUILD)
	$(CC) $(CFLAGS) $(QUEUE_CPPFLAGS) $(QUEUE_TEST_FLAGS) $< $(QUEUE_SRC) $(QUEUE_LDLIBS) -o $@

$(QUEUE_BUILD)/test_queue_nolock: tests/test_queue.c $(QUEUE_SRC) $(QUEUE_HDR) | $(QUEUE_BUILD)
	$(CC) $(CFLAGS) $(QUEUE_CPPFLAGS) $(QUEUE_TEST_FLAGS) -DQUEUE_NO_LOCK $< $(QUEUE_SRC) $(QUEUE_LDLIBS) -o $@

queue-test: $(QUEUE_BUILD)/test_queue
	./$(QUEUE_BUILD)/test_queue

queue-test-nolock: $(QUEUE_BUILD)/test_queue_nolock
	./$(QUEUE_BUILD)/test_queue_nolock

queue-clean:
	rm -f $(QUEUE_OBJ) $(QUEUE_LIB) $(QUEUE_BUILD)/test_queue $(QUEUE_BUILD)/test_queue_nolock $(QUEUE_BUILD)/queue_monitor
