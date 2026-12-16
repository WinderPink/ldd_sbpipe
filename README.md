# `sbpipe` — Character Device Pipe Driver

Bài tập lớn cuối học phần **Lập trình điều khiển thiết bị** (`LDD_CuoiKy_2026S1_project.pdf`).

## Cấu trúc thư mục

- `simplebuf.c`: Mã nguồn nền tảng ban đầu.
- `driver/`: Mã nguồn driver `sbpipe.c` và `Makefile` tạo module `sbpipe.ko`.
- `tests/`: Bộ kiểm thử C (`test_functional.c`, `test_stress.c`) và `Makefile`.
- `run_all_tests.sh`: Script duy nhất biên dịch, nạp module, chạy toàn bộ bộ test (TC01–TC13), kiểm tra `dmesg` và trả mã thoát `0` nếu tất cả đạt.
- `fault_injection/`: Phiên bản cố ý bỏ lock (`sbpipe_buggy.c`) và script `run_fault_test.sh` chứng minh bộ test bắt được lỗi đồng thời.
- `logs/`: Log chạy kiểm thử và `dmesg`.

## Yêu cầu môi trường

- Ubuntu x86-64, kernel `7.0.0-44-generic` (hoặc tương đương), >= 2 CPUs (`4` CPUs).
- Đã cài `build-essential` và `linux-headers-$(uname -r)`.

## Hướng dẫn biên dịch & chạy kiểm thử

1. Biên dịch driver và bộ test:
   ```bash
   make -C driver CC=x86_64-linux-gnu-gcc
   make -C tests CC=x86_64-linux-gnu-gcc
   ```

2. Chạy toàn bộ bộ kiểm thử (bao gồm stress test 65 giây với 4 luồng ghi + 4 luồng đọc và kiểm tra `dmesg`):
   ```bash
   sudo ./run_all_tests.sh
   ```
   - Có thể chỉnh thời lượng stress test (mặc định `65` giây): `sudo STRESS_SECS=65 ./run_all_tests.sh`
   - Log sau khi chạy được lưu tại `logs/latest_test.log` và `logs/latest_dmesg.log`.

3. Chạy kiểm thử phát hiện lỗi (trên bản cố ý bỏ lock):
   ```bash
   sudo ./fault_injection/run_fault_test.sh
   ```
