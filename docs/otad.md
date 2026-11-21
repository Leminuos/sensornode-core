# sensornode-otad

`sensornode-otad` điều phối OTA trên BeagleBone Black theo cơ chế A/B. Daemon nhận lệnh qua Unix socket, gọi SWUpdate để ghi slot inactive và báo trạng thái cho client.

## Chạy trên host x86

Trên host, otad chạy bằng môi trường giả trong `build/otad-test/`.

### Chuẩn bị

```bash
sudo apt install cmake g++ pkg-config python3 nlohmann-json3-dev libsqlite3-dev libmosquitto-dev libubootenv-dev
sudo apt install mosquitto mosquitto-clients libubootenv-tool
```

### Build và chạy test

```bash
tools/build-host.sh
(cd build && ctest --output-on-failure)
```

Test fail thì xem log tại `build/otad-smoke/<tên test>/otad.log`.

### Chạy thủ công

Terminal 1 chạy otad với installer giả (`-f`) và lệnh reboot giả (`-r`):

```bash
FAKE_SWU_PROGRESS=$PWD/build/otad-test/swupdateprog tests/otad/run-otad.sh \
    -t tests/otad/fake-swupdate/progress.py \
    -p build/otad-test/swupdateprog \
    -r tests/otad/fake-reboot/ok.sh
```

Terminal 2 gửi lệnh:

```bash
tests/otad/otactl.py status
tests/otad/otactl.py --until done -t 10 '{"cmd":"install","url":"http://host/x.swu"}'
tests/otad/otactl.py reboot
```

Kết quả của lệnh `install` và `reboot`:

```
  0.00  hello    ota=idle
  0.00  state    ota=downloading 0%
  0.00  reply    install ok=True
  0.20  progress ota=downloading 10%
  ...
  4.40  state    ota=done 100%

  0.00  hello    ota=done 100%
  0.00  state    ota=rebooting 100%
  0.00  reply    reboot ok=True
connection closed by otad
```

`otactl.py` gửi lệnh rồi in mọi message nhận được. Muốn chỉ nghe event thì chạy `tests/otad/otactl.py -t 0`, muốn xem JSON gốc thì thêm `--raw`.

## Chạy trên board

Các lệnh dùng địa chỉ mặc định: host `192.168.137.10`, board `192.168.137.100`. Image cần bật `sensornode-login` để có SSH.

### Build và deploy

Build và copy otad lên board:

```bash
tools/build-bbb.sh
tools/deploy-bbb.sh
```

Trên board, chạy bản vừa copy qua service. Bind mount mất sau reboot:

```bash
mount --bind /data/sensornode-core/sensornode-otad /usr/bin/sensornode-otad
systemctl restart sensornode-otad
journalctl -u sensornode-otad -f
```

### Gửi lệnh từ host

Image không có `python3` nên `otactl.py` không chạy trên board. Forward control socket về host bằng SSH rồi dùng `otactl.py` trên host:

```bash
ssh -N -L /tmp/ota.sock:/run/sensornode/ota.sock root@192.168.137.100 &

tests/otad/otactl.py -s /tmp/ota.sock status
tests/otad/otactl.py -s /tmp/ota.sock -t 0            # nghe event
```

Khi tạo lại tunnel, xoá `/tmp/ota.sock` cũ trước.

### Cài và reboot

```bash
tests/otad/otactl.py -s /tmp/ota.sock --until done -t 600 \
    '{"cmd":"install","url":"http://192.168.137.10:8000/release/sensornode-image-swu-bbb-sensornode-0.2.0.swu"}'
tests/otad/otactl.py -s /tmp/ota.sock reboot
```

Trên UI, thao tác tương ứng là **Update now** rồi **Reboot now**.

## Tra lỗi

Lỗi trả về trong `reply` khi lệnh bị từ chối:

| Lỗi | Nguyên nhân | Cách xử lý |
|---|---|---|
| `busy` | Đang tải hoặc cài | Chờ. otad chưa có lệnh huỷ |
| `reboot pending` | Đã cài xong | Gửi `reboot` trước |
| `trial boot` | Bản đang chạy chưa được commit | Chờ `ota-confirm-boot` |
| `no update available` | `install` không url, chưa có manifest | Kiểm tra MQTT, hoặc truyền url |
| `no update installed` | `reboot` khi chưa cài xong | Chỉ reboot ở `done` |
| `invalid url` | Không phải http(s), có khoảng trắng, quá dài | Sửa url |

## Tham số dòng lệnh

| Tham số | Mặc định | Ý nghĩa |
|---|---|---|
| `-f`, `--fake-installer` | tắt | Giả lập tải/cài bằng timer, không chạy SWUpdate |
| `-s`, `--socket-path` | `/run/sensornode/ota.sock` | Control socket |
| `-t`, `--swupdate-tool` | `/usr/bin/09-swupdate-args` | Tool cài, chạy dạng `tool <url>` |
| `-p`, `--progress-socket` | `/tmp/swupdateprog` | Progress socket của SWUpdate |
| `-r`, `--reboot-cmd` | `systemctl reboot` | Lệnh reboot, tách theo khoảng trắng |
| `-w`, `--sw-versions` | `/etc/sw-versions` | File version firmware |
| `-e`, `--fw-env-config` | `/etc/fw_env.config` | Cấu hình U-Boot env |
| `-k`, `--cmdline` | `/proc/cmdline` | Kernel command line |
| `-m`, `--mqtt-host` | tắt MQTT | Broker nhận manifest |
| `-P`, `--mqtt-port` | `1883` | Port broker |
| `-T`, `--mqtt-topic` | `ota/latest` | Topic manifest |
| `-S`, `--settings` | `/var/lib/sensornode-ota/settings.json` | File lưu `auto-mode` |
| `-n`, `--node-id` | MAC của interface vật lý | ID thiết bị trong MQTT client ID |
| `-F`, `--force-update` | tắt | Nhận mọi manifest hợp lệ, không so version. |
