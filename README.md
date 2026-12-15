## 1. Nền tảng thực thi
- **Hệ điều hành:** Ubuntu x86-64
- **Phiên bản Kernel:** 7.0.0-34-generic
- **Số CPU:** 16 CPUs (nproc = 16)

## 2. Cấu trúc thư mục
- `driver/sbpipe.c`: Mã nguồn driver sbpipe (ring buffer, mutex, wait queue, O_NONBLOCK, poll)
- `driver/Makefile`: Biên dịch `sbpipe.ko` không cảnh báo
- `tests/test_sbpipe.c`: Bộ kiểm thử chức năng (TC-02 đến TC-13)
- `tests/stress_sbpipe.c`: Stress test đa luồng 4W/4R tự kiểm chứng (TC-15)
- `tests/run_tests.sh`: Script duy nhất biên dịch, chạy toàn bộ bộ test và kiểm tra `dmesg`
- `README.md`: Hướng dẫn biên dịch và chạy kiểm thử

## 3. Hướng dẫn biên dịch & nạp thủ công
    cd driver
    make clean && make
    sudo insmod sbpipe.ko              # Mặc định capacity=4096
    # Hoặc: sudo insmod sbpipe.ko capacity=256
    ls -l /dev/sbpipe*
    sudo rmmod sbpipe

## 4. Chạy toàn bộ bộ kiểm thử tự động
    sudo -v
    ./tests/run_tests.sh 60            # Chạy đủ TC-01..TC-16 (stress test 60 giây)
    echo "Exit code: $?"               # Trả về 0 khi tất cả đạt và dmesg sạch

Log đầy đủ của lần chạy và `dmesg` được lưu tự động tại `logs/final_test_run.log` và `logs/final_dmesg.log`.
