CC ?= cc
CFLAGS ?= -O2 -g -std=gnu11 -Wall -Wextra -Werror -pthread
INCLUDES = -Iinclude -Iport -Icompat
KERNEL_SRCS = src/tron_kernel.c port/tron_port_native.c

.PHONY: all test clean
all: test

build/tron_kernel.o: src/tron_kernel.c include/tron/tron.h port/tron_port.h
	@mkdir -p build
	$(CC) $(CFLAGS) -Iinclude -Iport -c $< -o $@

build/tron_port_native.o: port/tron_port_native.c port/tron_port.h
	@mkdir -p build
	$(CC) $(CFLAGS) -Iinclude -Iport -c $< -o $@

build/tron_pthread.o: compat/tron_pthread.c compat/pthread.h compat/semaphore.h include/tron/tron.h
	@mkdir -p build
	$(CC) $(CFLAGS) -D_BITS_PTHREADTYPES_COMMON_H=1 -Iinclude -Iport -Icompat -c $< -o $@

build/test_kernel: tests/test_kernel.c build/tron_kernel.o build/tron_port_native.o
	$(CC) $(CFLAGS) -Iinclude -Iport -o $@ tests/test_kernel.c build/tron_kernel.o build/tron_port_native.o -lpthread

build/test_pthread_compat: tests/test_pthread_compat.c build/tron_kernel.o build/tron_port_native.o build/tron_pthread.o
	$(CC) $(CFLAGS) -D_BITS_PTHREADTYPES_COMMON_H=1 -Iinclude -Iport -Icompat -include compat/tron_time.h -o $@ tests/test_pthread_compat.c build/tron_kernel.o build/tron_port_native.o build/tron_pthread.o -lpthread

test: build/test_kernel build/test_pthread_compat
	./build/test_kernel
	./build/test_pthread_compat

clean:
	rm -rf build
