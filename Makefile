CC = gcc
AR ?= ar

PROJECT_CPPFLAGS = -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -Icommon -Iqueue
PROJECT_CFLAGS = -std=c11 -Wall -Wextra -pthread

COMMON_OBJECTS = build/common/protocol.o build/common/crc32.o build/common/socket_utils.o
QUEUE_OBJECTS = build/queue/queue.o
SERVER_OBJECTS = build/server/server.o build/server/worker.o
CLIENT_OBJECTS = build/client/client.o
STRESS_OBJECTS = build/tests/test_stress.o
OBJECTS = $(COMMON_OBJECTS) $(QUEUE_OBJECTS) $(SERVER_OBJECTS) $(CLIENT_OBJECTS) $(STRESS_OBJECTS)

.PHONY: all clean
all: bin/server bin/client bin/stress_test lib/libcommon.a

bin/server: $(SERVER_OBJECTS) $(QUEUE_OBJECTS) lib/libcommon.a
bin/server: LDLIBS += -lrt
bin/client: $(CLIENT_OBJECTS) lib/libcommon.a
bin/stress_test: $(STRESS_OBJECTS) lib/libcommon.a

bin/server bin/client bin/stress_test:
	@mkdir -p $(@D)
	$(CC) $(LDFLAGS) -pthread -o $@ $^ $(LDLIBS)

lib/libcommon.a: $(COMMON_OBJECTS)
	@mkdir -p $(@D)
	$(AR) rcs $@ $^

build/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(PROJECT_CPPFLAGS) $(CFLAGS) $(PROJECT_CFLAGS) -MMD -MP -c $< -o $@

clean:
	$(RM) -r build
	$(RM) bin/server bin/client bin/stress_test lib/libcommon.a

-include $(OBJECTS:.o=.d)
