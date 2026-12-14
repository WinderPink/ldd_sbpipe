# BÁO CÁO BÀI TẬP LỚN CUỐI HỌC PHẦN
## Môn: Lập trình điều khiển thiết bị — Học kỳ I, năm học 2026–2027
### Đề tài: Phát triển driver character device dạng pipe (`sbpipe`)

- **Sinh viên thực hiện:** `<Điền họ và tên>`
- **Mã sinh viên:** `<Điền MSSV>`
- **Git repository:** https://github.com/WinderPink/ldd_sbpipe
- **Lưu ý trình bày khi xuất PDF:** Tối đa 10 trang cho nội dung chính (Mục 1–7, không tính Phụ lục), cỡ chữ `12 pt`, các đoạn mã nguồn/lệnh dùng font đơn cách (monospace như `Consolas` / `DejaVu Sans Mono` / `Courier New`).

---

## 1. Nền tảng thực thi

- **Môi trường:** Máy ảo Ubuntu (`x86-64`) chạy trên VMware Virtual Platform.
- **Phiên bản kernel (`uname -r`):** `7.0.0-43-generic` (`#43-Ubuntu SMP PREEMPT_DYNAMIC`).
- **Số CPU (`nproc`):** `4` CPU (đáp ứng yêu cầu kiểm thử đa nhân để dễ bộc lộ race condition).
- **Trình biên dịch:** `gcc (Ubuntu 15.2.0-16ubuntu1) 15.2.0`.
- **Cách biên dịch và nạp module:**
  - Biên dịch module bằng Kbuild trong thư mục `driver/` với cờ kiểm tra chặt (`-Wall -Wextra -Wno-unused-parameter`):
    ```bash
    make -C driver
    ```
  - Biên dịch bộ kiểm thử C (`-Wall -Wextra -Werror -O2 -pthread`):
    ```bash
    make -C tests
    ```
  - Nạp module (tham số mặc định `capacity=4096`, `trace=0`) và kiểm tra node thiết bị:
    ```bash
    sudo insmod driver/sbpipe.ko
    ls -l /dev/sbpipe0 /dev/sbpipe1
    ```
  - Hoặc chạy toàn bộ quy trình tự động bằng một script duy nhất:
    ```bash
    sudo ./run_all_tests.sh
    ```

---

## 2. Thiết kế

### 2.1. Kiến trúc module và thiết bị
Từ mã nguồn nền tảng `simplebuf.c`, module `sbpipe.ko` (`driver/sbpipe.c`) cấp phát động một vùng số thiết bị cho `NDEVS = 2` bằng `alloc_chrdev_region()`, tạo lớp `/sys/class/sbpipe` bằng `class_create("sbpipe")`, khởi tạo `cdev` (gán `cdev.owner = THIS_MODULE` sau `cdev_init()`), và tạo tự động hai node `/dev/sbpipe0`, `/dev/sbpipe1` qua `device_create()`.

Mỗi thiết bị tương ứng một phần tử độc lập trong mảng `static struct sbpipe_dev devs[NDEVS]`, sở hữu ring buffer cấp phát động dung lượng `capacity` byte (tham số module, mặc định `4096`), khóa `mutex`, hai hàng đợi chờ (`read_q`, `write_q`) và bộ đếm `readers`/`writers` riêng — hai thiết bị hoàn toàn không chia sẻ trạng thái. Trong `sbpipe_open()`, driver gọi `stream_open(inode, file)` (và không khai báo `.llseek`), nên thiết bị hoạt động như luồng tuần tự và mọi lời gọi `lseek()` đều trả về `-ESPIPE`.

### 2.2. Cấu trúc Ring Buffer và các bất biến
Mỗi `struct sbpipe_dev` quản lý ring buffer qua 5 trường:
- `buf`: con trỏ vùng nhớ `kvzalloc(capacity, GFP_KERNEL)`
- `capacity`: dung lượng tối đa của buffer (`capacity > 0`)
- `head`: chỉ số byte cũ nhất chuẩn bị được đọc
- `tail`: chỉ số ô trống kế tiếp chuẩn bị được ghi
- `count`: số byte hợp lệ hiện có trong buffer

**Các bất biến (Invariants) luôn được duy trì trước và sau mỗi thao tác giữ khóa:**
1. `0 <= count <= capacity`
2. `0 <= head < capacity` và `0 <= tail < capacity`
3. `tail == (head + count) % capacity`
4. Số chỗ trống hiện tại luôn là `avail = capacity - count`
5. Dữ liệu hợp lệ theo thứ tự FIFO luôn nằm từ `head` đi tiến `count` byte theo phép chia dư `capacity`:
   - Nếu `head + count <= capacity`: dữ liệu liên tiếp tại `buf[head .. head + count - 1]`.
   - Nếu `head + count > capacity`: dữ liệu chia 2 đoạn `buf[head .. capacity - 1]` và `buf[0 .. tail - 1]`.

### 2.3. Hình vẽ trạng thái của một thiết bị `sbpipe_dev`

*(Gợi ý: khi xuất sang PDF, giữ khung sơ đồ khối / chèn hình vẽ lại gọn đẹp như sơ đồ trạng thái bên dưới.)*

```text
+-----------------------------------------------------------------------+
|                        struct sbpipe_dev (dev i)                      |
|  lock: struct mutex                                                   |
|  readers: uint   | writers: uint                                      |
|  read_q: wait_queue_head_t  | write_q: wait_queue_head_t              |
+-----------------------------------------------------------------------+
|  Ring Buffer (buf[0 .. capacity-1], mặc định 4096 byte)               |
|                                                                       |
|  [  trống  |  byte cũ nhất -> ... -> byte mới nhất  |    trống    ]   |
|            ^                                        ^                 |
|           head                                     tail               |
|            |<------------ count byte ------------->|                  |
|                                                                       |
|  Trạng thái rỗng (count == 0, head == tail):                          |
|    - writers > 0 : read() ngủ trên read_q (hoặc -EAGAIN nếu NONBLOCK) |
|    - writers == 0: read() trả về 0 (EOF)                              |
|    - poll()      : báo ghi được (EPOLLOUT)                            |
|                                                                       |
|  Trạng thái có dữ liệu & còn chỗ (0 < count < capacity):              |
|    - read()      : đọc tối đa min(req, count) byte                    |
|    - write()     : nếu req <= 64B & avail < req -> chờ đủ chỗ         |
|                    nếu req > 64B -> ghi tối đa min(req, avail) byte   |
|    - poll()      : báo đọc được & ghi được (EPOLLIN | EPOLLOUT)       |
|                                                                       |
|  Trạng thái đầy (count == capacity, avail == 0):                      |
|    - write()     : ngủ trên write_q (hoặc -EAGAIN nếu NONBLOCK)       |
|    - poll()      : báo đọc được (EPOLLIN), không báo EPOLLOUT         |
+-----------------------------------------------------------------------+
```

---

## 3. Xử lý đồng thời

### 3.1. Bảng biến dùng chung và lock bảo vệ

| Biến / Trường dữ liệu | Phạm vi chia sẻ | Lock bảo vệ | Ghi chú |
|---|---|---|---|
| `dev->buf[]` | Các reader/writer trên cùng thiết bị | `dev->lock` (`struct mutex`) | Đọc/ghi qua `copy_to_user`/`copy_from_user` khi giữ `dev->lock` |
| `dev->head`, `dev->tail`, `dev->count` | Các reader/writer & `poll()` | `dev->lock` (`struct mutex`) | Duy trì bất biến vòng đệm nguyên tử |
| `dev->readers`, `dev->writers` | `open()`, `release()`, `read()` | `dev->lock` (`struct mutex`) | Theo dõi EOF khi `writers == 0` |
| `dev->read_q`, `dev->write_q` | Reader, writer, `release()`, `poll()` | Lock nội bộ của `wait_queue_head_t` | Hàng đợi ngủ/đánh thức của kernel |
| `dev->capacity` | Chỉ đọc sau `sbpipe_init()` | Không cần lock (bất biến) | Gán một lần lúc nạp module |

### 3.2. Lý do chọn `struct mutex` thay vì `spinlock_t`
- Trong `sbpipe_read()` và `sbpipe_write()`, driver phải gọi `copy_to_user()` / `copy_from_user()` để sao chép dữ liệu giữa kernel space và user space. Các hàm này có thể gây **page fault** và dẫn tới ngủ (sleep) khi cấp phát/nạp trang nhớ người dùng.
- Theo quy tắc kernel và yêu cầu của đề bài (*không ngủ khi đang giữ spinlock*), tuyệt đối không được giữ `spinlock_t` trong khi gọi `copy_to_user()` / `copy_from_user()`.
- Với `struct mutex`:
  1. Cho phép `copy_to_user()`/`copy_from_user()` an toàn khi đang giữ khóa (giữ nguyên `head`/`tail`/`count` nếu gặp `-EFAULT` để buffer không bị thay đổi).
  2. Hỗ trợ `mutex_lock_interruptible()` để tiến trình đang chờ lock có thể nhận tín hiệu và trả về `-ERESTARTSYS`.
  3. Đảm bảo tính nguyên tử (atomic) cho toàn bộ thao tác ghi `<= 64` byte mà không xen kẽ với tiến trình ghi khác.

### 3.3. Trình tự ngủ và đánh thức (chỉ rõ chỗ nhả lock & kiểm tra lại điều kiện)

**a) Tiến trình đọc (`sbpipe_read`):**
1. Giữ khóa bằng `mutex_lock_interruptible(&dev->lock)`.
2. Vào vòng lặp `while (dev->count == 0)`:
   - Nếu `dev->writers == 0`: **nhả khóa** `mutex_unlock(&dev->lock)` và trả về `0` (EOF).
   - Nếu `O_NONBLOCK`: **nhả khóa** `mutex_unlock(&dev->lock)` và trả về `-EAGAIN`.
   - Gọi `prepare_to_wait(&dev->read_q, &wait, TASK_INTERRUPTIBLE)` khi vẫn đang giữ `dev->lock`.
   - **Kiểm tra điều kiện dưới khóa:** nếu `dev->count == 0 && dev->writers > 0 && !signal_pending(current)`:
     - **Nhả khóa** `mutex_unlock(&dev->lock)` **trước khi** gọi `schedule()` để ngủ (đảm bảo phía ghi hoặc `release()` có thể lấy `dev->lock` để ghi dữ liệu và đánh thức).
     - Sau khi tỉnh dậy: gọi `finish_wait(&dev->read_q, &wait)` và lấy lại khóa `mutex_lock_interruptible(&dev->lock)`.
   - Ngược lại gọi `finish_wait(&dev->read_q, &wait)`.
   - Kiểm tra `signal_pending(current)` khi buffer vẫn rỗng và còn writer: nếu có signal thì nhả khóa và trả về `-ERESTARTSYS`.
   - Vòng `while (dev->count == 0)` **tự động kiểm tra lại điều kiện** sau khi lấy lại lock (tránh mất đánh thức hoặc trường hợp reader khác đã đọc hết trước).
3. Copy dữ liệu ra user space trước khi sửa `head`/`count` (nếu lỗi copy -> nhả lock, trả `-EFAULT`, buffer giữ nguyên).
4. Cập nhật `head` và `count`, gọi `wake_up_interruptible_all(&dev->write_q)` để đánh thức các writer đang chờ chỗ trống, cuối cùng nhả `dev->lock`.

**b) Tiến trình ghi (`sbpipe_write`):**
1. Giữ khóa `mutex_lock_interruptible(&dev->lock)`.
2. Tính ngưỡng chỗ trống tối thiểu cần đợi:
   - Nếu `count <= 64` (và `count <= dev->capacity`): `need = count` (chờ đủ toàn bộ gói để ghi nguyên vẹn một lần).
   - Ngược lại (`count > 64`): `need = 1` (còn ít nhất 1 byte trống là ghi ngay nhiều nhất có thể).
3. Vào vòng lặp `while (dev->capacity - dev->count < need)`:
   - Kiểm tra `O_NONBLOCK` -> nhả lock, trả `-EAGAIN`.
   - Thực hiện `prepare_to_wait(&dev->write_q, &wait, TASK_INTERRUPTIBLE)`, kiểm tra điều kiện dưới lock, **nhả `dev->lock`** rồi gọi `schedule()`, sau khi tỉnh thì `finish_wait` và **lấy lại `dev->lock`**, kiểm tra signal (`-ERESTARTSYS`) và quay lại `while` để **kiểm tra lại điều kiện**.
4. Copy `n = min(count, avail)` byte vào `buf` ở vị trí `tail` (nếu `-EFAULT` -> nhả lock, không cập nhật `tail`/`count`).
5. Cập nhật `tail`, `count`, gọi `wake_up_interruptible_all(&dev->read_q)` đánh thức reader, rồi nhả `dev->lock`.

**c) Đóng thiết bị (`sbpipe_release`):**
- Khi `dev->writers` giảm về `0`, gọi `wake_up_interruptible_all(&dev->read_q)` để các reader đang ngủ trên buffer rỗng tỉnh dậy và trả về `0` (EOF).

---

## 4. Thiết kế kiểm thử

### 4.1. Danh sách chi tiết các Test Case

- **TC01 — Tạo node thiết bị & hành vi stream (`stream_open`)**
  - *Yêu cầu kiểm tra:* Cấu trúc mục 2, 4 (tạo `/dev/sbpipe0`, `/dev/sbpipe1`, `lseek()` trả về `ESPIPE`).
  - *Điều kiện đầu:* Module `sbpipe.ko` đã được nạp.
  - *Các bước:* `stat()` hai node thiết bị; mở `/dev/sbpipe0` với `O_RDWR`, gọi `lseek(fd, 0, SEEK_SET)`.
  - *Kết quả mong đợi & Tiêu chí đạt:* Cả hai là char device, cùng major, khác minor; `lseek` trả `-1` với `errno == ESPIPE`.

- **TC02 — Độc lập trạng thái giữa hai thiết bị**
  - *Yêu cầu kiểm tra:* Cấu trúc mục 3 (`/dev/sbpipe0` và `/dev/sbpipe1` không dùng chung trạng thái).
  - *Điều kiện đầu:* Cả 2 thiết bị rỗng.
  - *Các bước:* Mở `sbpipe0` (`O_WRONLY` và `O_RDONLY|O_NONBLOCK`) và `sbpipe1` (`O_RDONLY|O_NONBLOCK`), ghi `"DEV0_ONLY"` vào `sbpipe0`, đọc từ `sbpipe1` rồi đọc từ `sbpipe0`.
  - *Kết quả mong đợi & Tiêu chí đạt:* Đọc `sbpipe1` không có dữ liệu (`0` hoặc `-1`/`EAGAIN`); đọc `sbpipe0` thu đủ `"DEV0_ONLY"` (9 byte).

- **TC03 — Đọc/ghi FIFO và quấn vòng (wrap-around) ring buffer**
  - *Yêu cầu kiểm tra:* Hành vi bảng dòng 1 (`read()` có dữ liệu) và dòng 4 (`write()` còn chỗ).
  - *Điều kiện đầu:* `/dev/sbpipe0` rỗng (`capacity = 4096`).
  - *Các bước:* Ghi `3000` byte mẫu tăng dần; đọc `2000` byte; ghi thêm `3000` byte (vượt qua chỉ số `4096` để quấn vòng); đọc `1000` byte đầu còn lại rồi đọc `3000` byte tiếp theo.
  - *Kết quả mong đợi & Tiêu chí đạt:* Toàn bộ byte đọc ra khớp chính xác theo thứ tự FIFO.

- **TC04 — `read()` chặn khi buffer rỗng và còn writer**
  - *Yêu cầu kiểm tra:* Hành vi bảng dòng 2 (`read()` ngủ khi rỗng và còn tiến trình ghi).
  - *Điều kiện đầu:* `/dev/sbpipe0` rỗng, mở sẵn `wfd` (`O_WRONLY`) và `rfd` (`O_RDONLY`).
  - *Các bước:* Tạo luồng reader gọi `read(rfd, ...)`; luồng chính ngủ `150 ms` rồi ghi `"HELLO_WAIT"` (10 byte) vào `wfd`.
  - *Kết quả mong đợi & Tiêu chí đạt:* Reader nhận đủ `"HELLO_WAIT"` và thời gian chờ đo được `>= 100 ms`.

- **TC05 — `read()` trả về `0` (EOF) khi hết writer**
  - *Yêu cầu kiểm tra:* Hành vi bảng dòng 3 (`read()` rỗng, không còn tiến trình ghi nào mở).
  - *Điều kiện đầu:* `/dev/sbpipe0` rỗng.
  - *Các bước:* (A) Mở `wfd` và `rfd`, đóng `wfd`, gọi `read(rfd, ...)`. (B) Mở `wfd` và `rfd`, cho luồng reader ngủ trên `read(rfd, ...)`, sau `120 ms` luồng chính đóng `wfd`.
  - *Kết quả mong đợi & Tiêu chí đạt:* Cả 2 trường hợp `read()` đều trả về `0`; ở (B) reader thực sự ngủ `>= 80 ms` trước khi tỉnh.

- **TC06 — `write()` ghi tối đa phần trống và ngủ khi đầy**
  - *Yêu cầu kiểm tra:* Hành vi bảng dòng 4 (`write()` còn chỗ trống) và dòng 5 (`write()` buffer đầy).
  - *Điều kiện đầu:* `/dev/sbpipe0` rỗng.
  - *Các bước:* Ghi `4000` byte, sau đó ghi tiếp `200` byte (lớn hơn `64B`). Tiếp theo cho luồng writer ghi `"UNBLOCKED_MSG"` (13 byte) vào buffer đang đầy; luồng chính ngủ `150 ms` rồi đọc `128` byte giải phóng chỗ, sau đó đọc hết phần còn lại.
  - *Kết quả mong đợi & Tiêu chí đạt:* Lần ghi `200` byte trả về `96`; writer bị chặn ít nhất `100 ms` rồi ghi thành công `13` byte và dữ liệu cuối trùng khớp `"UNBLOCKED_MSG"`.

- **TC07 — `write()` tối đa 64 byte nguyên tử, không xen kẽ**
  - *Yêu cầu kiểm tra:* Hành vi bảng dòng 6 (`write()` tối đa 64 byte lưu toàn bộ một lần, không xen kẽ).
  - *Điều kiện đầu:* `/dev/sbpipe0` rỗng.
  - *Các bước:* (A) Điền `4064` byte (còn `32` byte trống), gọi `write` `64` byte với `O_NONBLOCK`. (B) Dọn rỗng, chạy 4 luồng writer đồng thời ghi các gói độ dài `17, 31, 48, 64` byte (`400` gói/luồng, đóng khung `[tag][len][tag...]`), 1 luồng reader đọc từng đoạn lẻ `23` byte để kiểm tra ranh giới gói.
  - *Kết quả mong đợi & Tiêu chí đạt:* (A) Trả `-1`, `errno == EAGAIN` (không ghi dở `32` byte). (B) Tất cả `1600` gói đọc ra nguyên vẹn, không xen kẽ bất kỳ byte nào giữa các writer.

- **TC08 — Chế độ không chặn `O_NONBLOCK`**
  - *Yêu cầu kiểm tra:* Hành vi bảng dòng 7 (`read()`/`write()` lẽ ra phải ngủ trả `-EAGAIN`).
  - *Điều kiện đầu:* Mở `wfd` và `rfd` với `O_NONBLOCK`.
  - *Các bước:* Đọc khi buffer rỗng (còn writer); điền đầy `4096` byte rồi gọi `write()`.
  - *Kết quả mong đợi & Tiêu chí đạt:* Cả 2 lời gọi đều trả về `-1` với `errno == EAGAIN`.

- **TC09 — Ngắt lời gọi đang ngủ bằng tín hiệu (`-ERESTARTSYS`)**
  - *Yêu cầu kiểm tra:* Hành vi bảng dòng 8 (`read()`/`write()` đang ngủ nhận signal trả `-ERESTARTSYS`).
  - *Điều kiện đầu:* Cài handler `SIGUSR1` qua `sigaction` với `sa_flags = 0` (không đặt `SA_RESTART` để `-ERESTARTSYS` lộ ra thành `EINTR` ở user space).
  - *Các bước:* Cho 1 luồng ngủ trên `read()` (buffer rỗng) rồi gửi `pthread_kill(..., SIGUSR1)` sau `100 ms`; lặp lại với 1 luồng ngủ trên `write()` (buffer đầy `4096` byte).
  - *Kết quả mong đợi & Tiêu chí đạt:* Cả `read()` và `write()` đều thoát ngủ ngay, trả về `-1` với `errno == EINTR` và biến cờ signal được bật.

- **TC10 — Con trỏ user không hợp lệ (`-EFAULT`) và bảo toàn buffer**
  - *Yêu cầu kiểm tra:* Hành vi bảng dòng 9 (`read()`/`write()` con trỏ user không hợp lệ trả `-EFAULT`, buffer không thay đổi).
  - *Điều kiện đầu:* Ghi chuỗi mốc `"KEEP_ME_INTACT"` (14 byte) vào `/dev/sbpipe0`.
  - *Các bước:* Gọi `write(wfd, (void *)0x1234, 16)` và `read(rfd, (void *)0x1234, 8)`, sau đó đọc lại toàn bộ buffer bằng con trỏ hợp lệ.
  - *Kết quả mong đợi & Tiêu chí đạt:* Hai lời gọi lỗi đều trả `-1`, `errno == EFAULT`; lần đọc hợp lệ thu về đúng `14` byte `"KEEP_ME_INTACT"` và không còn byte dư.

- **TC11 — Hỗ trợ `poll()`**
  - *Yêu cầu kiểm tra:* Hành vi bảng dòng 10 (`poll()` báo đọc được khi có dữ liệu, ghi được khi còn chỗ trống).
  - *Điều kiện đầu:* `/dev/sbpipe0` mở `O_RDWR`, rỗng.
  - *Các bước:* Gọi `poll()` (`POLLIN|POLLOUT`, `timeout=0`) ở 3 trạng thái: rỗng, có `8` byte, đầy `4096` byte; sau đó dọn rỗng, cho 1 luồng chờ `poll(POLLIN)` và luồng chính ghi `"WAKE"` sau `100 ms`.
  - *Kết quả mong đợi & Tiêu chí đạt:* Rỗng -> chỉ `POLLOUT`; có dữ liệu & chưa đầy -> `POLLIN|POLLOUT`; đầy -> chỉ `POLLIN`; luồng chờ `poll` tỉnh dậy với `ret == 1` và `POLLIN`.

- **TC12 — Gỡ module `rmmod`**
  - *Yêu cầu kiểm tra:* Hành vi bảng dòng 11 (`rmmod` từ chối khi còn file mở, gỡ sạch sau khi đóng hết).
  - *Điều kiện đầu:* `sbpipe.ko` đang nạp.
  - *Các bước:* Giữ mở fd tới `/dev/sbpipe0` (`exec 3<>/dev/sbpipe0`), chạy `rmmod sbpipe`; sau đó đóng fd (`exec 3>&-`), chạy `rmmod sbpipe` và kiểm tra `/dev/sbpipe*` + `lsmod`.
  - *Kết quả mong đợi & Tiêu chí đạt:* Lần `rmmod` đầu thất bại; lần sau thành công, không còn `/dev/sbpipe0`, `/dev/sbpipe1` hay entry trong `lsmod`.

- **TC13 — Stress test đa luồng (`4` luồng ghi + `4` luồng đọc, `65` giây) & Kiểm tra `dmesg`**
  - *Yêu cầu kiểm tra:* Tính đúng đắn mục 1, 2, 3 và Hành vi bảng dòng 6.
  - *Điều kiện đầu:* `/dev/sbpipe0` rỗng; `4` luồng writer và `4` luồng reader đồng bộ xuất phát bằng `pthread_barrier_t`.
  - *Các bước:* Mỗi writer liên tục ghi gói `64` byte chứa `magic`, `writer_id`, `seq`, `payload` và checksum FNV-1a trong `65` giây rồi đóng fd; mỗi reader đọc các gói `64` byte cho tới EOF, kiểm tra checksum và ghi nhận mảng `seen[writer_id][seq]`; cuối test quét delta `dmesg`.
  - *Kết quả mong đợi & Tiêu chí đạt:* `total_sent == total_read > 0`, `corrupt == 0`, `dup == 0`, `missing == 0` (mọi gói đọc đúng 1 lần); `dmesg` không có `oops`, `BUG`, `WARNING`.

### 4.2. Bảng đối chiếu Yêu cầu đặc tả ↔ Test Case

| Mục đặc tả | Nội dung yêu cầu | Test Case kiểm tra |
|---|---|---|
| Cấu trúc 1–2 | 1 module `sbpipe.ko`, tự động tạo `/dev/sbpipe0`, `/dev/sbpipe1` | `TC01`, `TC12` |
| Cấu trúc 3 | Hai thiết bị có ring buffer, lock, wait queue riêng | `TC02`, `TC13` |
| Cấu trúc 4 | `stream_open()`, `lseek()` trả về `ESPIPE` | `TC01` |
| Bảng dòng 1 | `read()` có dữ liệu -> FIFO, xóa khỏi buffer | `TC03`, `TC13` |
| Bảng dòng 2 | `read()` rỗng, còn writer -> ngủ | `TC04` |
| Bảng dòng 3 | `read()` rỗng, hết writer -> trả về `0` | `TC05` |
| Bảng dòng 4 | `write()` còn chỗ -> lưu nhiều nhất có thể | `TC03`, `TC06` |
| Bảng dòng 5 | `write()` đầy -> ngủ chờ giải phóng chỗ | `TC06`, `TC13` |
| Bảng dòng 6 | `write()` `<= 64` byte -> lưu một lần, không xen kẽ | `TC07`, `TC13` |
| Bảng dòng 7 | `O_NONBLOCK` lẽ ra phải ngủ -> `-EAGAIN` | `TC07`, `TC08` |
| Bảng dòng 8 | Đang ngủ gặp signal -> `-ERESTARTSYS` | `TC09` |
| Bảng dòng 9 | Con trỏ user không hợp lệ -> `-EFAULT`, buffer không đổi | `TC10` |
| Bảng dòng 10 | `poll()` báo đọc được / ghi được đúng trạng thái | `TC11` |
| Bảng dòng 11 | `rmmod` khi còn file mở bị từ chối; đóng hết gỡ sạch | `TC12` |
| Đúng đắn 1 | Mỗi byte ghi được đọc đúng một lần | `TC07`, `TC13` |
| Đúng đắn 2 | Không ngủ khi giữ spinlock / lock phía đánh thức cần | Thiết kế mục 3 + `TC13` |
| Đúng đắn 3 | `dmesg` không có `oops`, `BUG`, `WARNING` | `run_all_tests.sh` (`TC01`–`TC13`) |
| Kiểm thử 3 | Bộ test phát hiện được lỗi thật khi cố ý bỏ lock | `fault_injection/run_fault_test.sh` |

---

## 5. Kết quả kiểm thử

Toàn bộ bộ kiểm thử được chạy bằng `sudo ./run_all_tests.sh` trên kernel `7.0.0-43-generic` (`4` CPUs), script kết thúc với **mã thoát `0`**.

| Mã Test Case | Kết quả | Bằng chứng quan sát được |
|---|---|---|
| `TC01` | **Đạt** | `/dev/sbpipe0` (`239, 0`) và `/dev/sbpipe1` (`239, 1`) tạo đúng; `lseek` trả `-1` (`ESPIPE`) |
| `TC02` | **Đạt** | Dữ liệu ghi vào `sbpipe0` không xuất hiện ở `sbpipe1` |
| `TC03` | **Đạt** | Ghi/đọc `3000` byte quấn vòng qua mốc `4096` byte khớp 100% |
| `TC04` | **Đạt** | Reader ngủ chờ `~150 ms` và nhận đủ `10` byte `"HELLO_WAIT"` |
| `TC05` | **Đạt** | `read()` trả về `0` cả khi writer đóng trước và đóng trong lúc reader đang ngủ |
| `TC06` | **Đạt** | Ghi `200` byte khi còn `96` chỗ trả `96`; writer thứ 2 ngủ tới khi reader giải phóng `128` byte |
| `TC07` | **Đạt** | `O_NONBLOCK` 64B khi còn 32B trả `-EAGAIN`; 1600 gói `<=64B` từ 4 writer không trộn |
| `TC08` | **Đạt** | `read()` khi rỗng và `write()` khi đầy với `O_NONBLOCK` đều trả `EAGAIN` |
| `TC09` | **Đạt** | `SIGUSR1` đánh thức `read()`/`write()` đang ngủ, trả về `-1` với `EINTR` (`-ERESTARTSYS`) |
| `TC10` | **Đạt** | Con trỏ `0x1234` trả `EFAULT`; đọc lại được nguyên vẹn `14` byte `"KEEP_ME_INTACT"` |
| `TC11` | **Đạt** | `poll()` báo đúng `POLLOUT` / `POLLIN` và thức dậy khi có dữ liệu |
| `TC12` | **Đạt** | `rmmod sbpipe` bị từ chối khi `/dev/sbpipe0` đang mở; đóng xong gỡ sạch |
| `TC13` | **Đạt** | `65s` (4W + 4R): ghi `110,570,841` gói (`7,076,533,824` byte), đọc `110,570,841` gói; `0` lỗi checksum, `0` lặp, `0` mất |

**Trích đoạn `dmesg` trong quá trình kiểm thử (`logs/latest_dmesg.log`):**
```text
[12470.974095] sbpipe: loaded 2 devices at 239:0 (capacity=4096, trace=0)
[12537.049137] sbpipe: unloaded
```
Không xuất hiện bất kỳ thông báo `Oops`, `BUG`, hay `WARNING` nào. Không có test case nào không đạt.

---

## 6. Một lỗi đồng thời đã thử nghiệm và phân tích

Để kiểm chứng khả năng phát hiện lỗi thật của bộ test theo yêu cầu đề bài, nhóm thực hiện tạo phiên bản cố ý **bỏ khóa bảo vệ `mutex`** tại `fault_injection/sbpipe_buggy.c` và chạy `sudo ./fault_injection/run_fault_test.sh`.

- **Hiện tượng quan sát được (`logs/fault_injection.log`):**
  - `TC07` thất bại tại `test_functional.c:396`: `[FAIL] tc07_atomic_write_le64:396: unexpected read return 0`.
  - `TC10` thất bại tại `test_functional.c:578`: `[FAIL] tc10_efault_buffer_unchanged:578: buffer altered after EFAULT (n=14)`.
  - `test_stress` (5 giây) cũng thất bại / quá thời gian chờ (`[DETECTED] test_stress failed/timed out on sbpipe_buggy as expected!`).
- **Cách lần ra dòng mã gây lỗi:**
  - Khi 4 luồng writer ở `TC07` chạy song song trên `4` CPU, chúng cùng đọc `dev->tail` và `dev->count` tại `sbpipe_buggy.c:135–136` (`tail = READ_ONCE(dev->tail); count_snap = READ_ONCE(dev->count);`) trước khi bất kỳ luồng nào kịp cập nhật `dev->tail = (tail + n) % dev->capacity; dev->count += n;` tại dòng `151–152`.
  - Hệ quả là hai writer ghi đè vào cùng vùng nhớ ở `tail`, đồng thời cập nhật `dev->count += n` bị mất (lost update), làm tổng số byte đếm trong `count` nhỏ hơn tổng số byte lẽ ra phải có -> luồng reader trong `TC07` nhận EOF sớm (`read` trả `0`) trước khi đọc đủ `1600` gói. Đồng thời sự lệch pha giữa `head`, `tail` và `count` khiến bước `drain_dev()` ở `TC10` không dọn sạch phần dữ liệu sai lệch còn sót lại trong `buf`.
  - Ngoài ra, ở `test_stress`, việc thiếu khóa làm mất đánh thức / sai lệch `dev->count` khiến luồng reader/writer bị treo hoặc sai dữ liệu.
- **Cách sửa:**
  - Bảo vệ toàn bộ vùng kiểm tra điều kiện, `copy_to_user`/`copy_from_user` và cập nhật `head`, `tail`, `count` bằng `dev->lock` (`struct mutex`) như trong `driver/sbpipe.c` (`sbpipe_read` dòng `106–157`, `sbpipe_write` dòng `171–222`), chỉ nhả lock khi gọi `schedule()` và kiểm tra lại điều kiện trong vòng `while` sau khi lấy lại lock. Sau khi sửa, toàn bộ `TC01`–`TC13` đều đạt `100%`.

---

## 7. Tài liệu tham khảo

1. Jonathan Corbet, Alessandro Rubini, Greg Kroah-Hartman, *Linux Device Drivers*, 3rd Edition, O'Reilly Media.
2. Mã nguồn mẫu trên lớp: `simplebuf.c` (ELT3297 — character device cơ bản với 2 thiết bị, `cdev`, `class`, `device`).
3. Tài liệu nhân Linux (Linux Kernel Source & Docs v7.0): `include/linux/fs.h` (`stream_open`), `include/linux/wait.h` (`prepare_to_wait`, `finish_wait`), `include/linux/mutex.h`, `include/linux/poll.h`.

---

## Phụ lục: Toàn bộ log lần chạy test cuối cùng và kết quả `dmesg` (nguyên văn)

### A. Log chạy bộ kiểm thử (`logs/latest_test.log`)
```text
=== sbpipe Full Verification Suite ===
Date      : 2026-12-14T17:25:21+07:00
Kernel    : 7.0.0-43-generic
CPUs      : 4
Stress    : 65s

[1/6] Building driver and test binaries...
make: Entering directory '/home/phong/Ldd_Project/driver'
make -C /lib/modules/7.0.0-43-generic/build M=/home/phong/Ldd_Project/driver modules
make[1]: Entering directory '/usr/src/linux-headers-7.0.0-43-generic'
make[2]: Entering directory '/home/phong/Ldd_Project/driver'
warning: the compiler differs from the one used to build the kernel
  The kernel was built by: x86_64-linux-gnu-gcc (Ubuntu 15.2.0-16ubuntu1) 15.2.0
  You are using:           gcc (Ubuntu 15.2.0-16ubuntu1) 15.2.0
  CC [M]  sbpipe.o
  MODPOST Module.symvers
  CC [M]  sbpipe.mod.o
  CC [M]  .module-common.o
  LD [M]  sbpipe.ko
  BTF [M] sbpipe.ko
Skipping BTF generation for sbpipe.ko due to unavailability of vmlinux
make[2]: Leaving directory '/home/phong/Ldd_Project/driver'
make[1]: Leaving directory '/usr/src/linux-headers-7.0.0-43-generic'
make: Leaving directory '/home/phong/Ldd_Project/driver'
make: Entering directory '/home/phong/Ldd_Project/tests'
gcc -Wall -Wextra -Werror -O2 -pthread -o test_functional test_functional.c
gcc -Wall -Wextra -Werror -O2 -pthread -o test_stress test_stress.c
make: Leaving directory '/home/phong/Ldd_Project/tests'
[2/6] Loading sbpipe.ko...
crw------- 1 root root 239, 0 Dec 14 17:25 /dev/sbpipe0
crw------- 1 root root 239, 1 Dec 14 17:25 /dev/sbpipe1
[3/6] Running functional test suite (TC01-TC11)...
Running TC01: Device nodes & stream_open (lseek ESPIPE)...
  [PASS] TC01
Running TC02: Device state isolation...
  [PASS] TC02
Running TC03: FIFO ordering & ring buffer wrap-around...
  [PASS] TC03
Running TC04: Blocking read() wakeup on data...
  [PASS] TC04
Running TC05: read() EOF (returns 0 when no writers)...
  [PASS] TC05
Running TC06: Partial write & blocking write when full...
  [PASS] TC06
Running TC07: Atomic write <= 64 bytes (no partial/interleave)...
  [PASS] TC07
Running TC08: O_NONBLOCK -> -EAGAIN...
  [PASS] TC08
Running TC09: Signal interrupts sleeping read/write (-ERESTARTSYS -> EINTR)...
  [PASS] TC09
Running TC10: Invalid user pointer (-EFAULT, buffer unchanged)...
  [PASS] TC10
Running TC11: poll() readability & writability...
  [PASS] TC11

Functional test summary: 0 failures
[4/6] Running multi-threaded stress test (TC13)...
Running TC13: Stress test (4 writers, 4 readers, 65s)...
  Sent packets   : 110570841 (7076533824 bytes)
  Read packets   : 110570841 (7076533824 bytes)
  Corrupt/mixed  : 0
  Duplicates     : 0
  Missing/wrong  : 0
  [PASS] TC13
[5/6] Running TC12: rmmod refusal while open & clean unload...
  [OK] rmmod refused while /dev/sbpipe0 is open
  [PASS] TC12
[6/6] Checking dmesg for Oops, BUG, or WARNING...
[12470.974095] sbpipe: loaded 2 devices at 239:0 (capacity=4096, trace=0)
[12537.049137] sbpipe: unloaded
```

### B. Kết quả `dmesg` (`logs/latest_dmesg.log`)
```text
[12470.974095] sbpipe: loaded 2 devices at 239:0 (capacity=4096, trace=0)
[12537.049137] sbpipe: unloaded
```
