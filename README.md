# sbpipe — Linux Character Device Pipe Driver

Bài tập lớn cuối học phần môn **Lập trình điều khiển thiết bị** (UET-VNU).

## Cấu trúc thư mục
- `driver/`: Mã nguồn kernel module `sbpipe.c`, bản đối chứng bỏ lock `sbpipe_buggy.c`, và `Makefile`.
- `tests/`: Bộ kiểm thử C đa luồng (`test_sbpipe.c`) kiểm tra TC01–TC10.
- `run_tests.sh`: Script tự động nạp module, chạy toàn bộ bộ test (TC01–TC12), kiểm tra `dmesg` và trả về exit code `0` khi tất cả đạt.

## Nền tảng kiểm thử
- QEMU ARM64 (`-machine virt -cpu cortex-a57 -smp 4 -m 1024`)
- Kernel: Linux `7.0.0 #1 SMP PREEMPT aarch64`

## Cách biên dịch và chạy
```bash
# 1. Biên dịch kernel module
make -C driver ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-

# 2. Biên dịch bộ test C (static)
aarch64-linux-gnu-gcc -O2 -Wall -pthread -static tests/test_sbpipe.c -o tests/test_sbpipe

# 3. Chạy kiểm thử trong QEMU (60s stress test)
/root/run_tests.sh 60 /root/sbpipe.ko

# 4. Chạy đối chứng trên driver bỏ lock
/root/run_tests.sh 10 /root/sbpipe_buggy.ko
