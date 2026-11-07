# Protocol của các daemon

Tài liệu mô tả cách client nói chuyện với các daemon của sensornode-core.

| Daemon | Socket | Quyền | Lệnh |
|---|---|---|---|
| telemetryd | `/run/sensornode/telemetry.sock` | `sensornode` | `ping`, `get_latest`, `set_interval`, `mqtt_test` |
| settingsd | `/run/sensornode/settings.sock` | `sensornode` | `ping`, `set`, `reset` |
| otad | `/run/sensornode/ota.sock` | root | `ping`, `status`, `install`, `reboot`, `dismiss_rollback`, `check` |
| powerd | `/run/sensornode/power.sock` | root | `ping`, `reboot` |

```mermaid
flowchart LR
    UI[UI / client]
    T[telemetryd]
    S[settingsd]
    O[otad]
    P[powerd]
    B[(MQTT broker)]

    UI <-->|telemetry.sock| T
    UI <-->|settings.sock| S
    UI <-->|ota.sock| O
    UI <-->|power.sock| P
    T -->|sampling_period_s lúc khởi động, theo dõi mqtt_host| S
    O -->|theo dõi mqtt_host| S
    T -->|publish telemetry, status| B
    B -->|ota/latest| O
```

## Một phiên kết nối

Các daemon dùng chung trình tự này:

```mermaid
sequenceDiagram
    participant C as Client
    participant D as Daemon

    C->>D: kết nối socket
    D-->>C: hello (trạng thái hiện tại)

    C->>D: lệnh, ví dụ ping id=1
    D-->>C: reply ok=true id=1

    C->>D: lệnh sai, ví dụ foo
    D-->>C: reply ok=false error="unknown command"

    Note over D: trạng thái thay đổi
    D-->>C: event (gửi tới mọi client)
```

1. Client kết nối, daemon gửi ngay `hello`.
2. Client gửi lệnh, daemon trả đúng một `reply` cho mỗi lệnh, theo thứ tự đã gửi.
3. Khi trạng thái đổi, daemon gửi event tới mọi client đang kết nối.

Client nên lấy trạng thái từ `hello` rồi cập nhật theo event, không cần hỏi định kỳ. Event có thể đến xen giữa lệnh và reply nên luôn phân biệt message bằng trường `type`.

### Lệnh

**Client gửi**

```json
{
    "cmd": "ping",
    "id": 1
}
```

| Trường | Bắt buộc | Ý nghĩa |
|---|---|---|
| `cmd` | Có | Tên lệnh |
| `id` | Không | Bất kỳ giá trị JSON nào, được trả lại nguyên vẹn trong reply |

**Daemon trả về**, khi thành công và khi lỗi:

```json
{
    "cmd": "ping",
    "id": 1,
    "ok": true,
    "type": "reply"
}

{
    "cmd": "foo",
    "error": "unknown command",
    "ok": false,
    "type": "reply"
}
```

| Field | Ý nghĩa |
|---|---|
| `type` | Luôn là `reply` |
| `ok` | `true` nếu lệnh được nhận |
| `error` | Lý do, chỉ có khi `ok` là `false` |
| `cmd`, `id` | Lặp lại từ lệnh. Không có nếu lệnh thiếu hoặc không parse được |

### Lỗi chung

| `error` | Nguyên nhân |
|---|---|
| `invalid json` | Dòng không phải object JSON |
| `missing cmd` | Thiếu `cmd` hoặc `cmd` không phải chuỗi |
| `unknown command` | Daemon không hỗ trợ lệnh này |

### Giới hạn kết nối

| Giới hạn | Giá trị | Vượt quá thì |
|---|---|---|
| Độ dài một dòng | 4096 byte | Daemon đóng kết nối |
| Số client cùng lúc | 16 | Client mới bị từ chối |
| Dữ liệu chờ gửi cho một client | 64 KB | Daemon đóng kết nối với client đọc chậm |

Thư mục `/run/sensornode` thuộc group `sensornode` với quyền `2770`, socket có quyền `0660`. Client phải chạy với user thuộc group `sensornode`.

### Test nhanh

```bash
socat - UNIX-CONNECT:/run/sensornode/telemetry.sock
{"cmd":"get_latest","id":1}
```

Trên host, chạy daemon với `-s <đường dẫn socket>` để không cần quyền root.

## telemetryd

Đọc cảm biến theo chu kỳ, lưu SQLite và publish MQTT.

```mermaid
sequenceDiagram
    participant C as Client
    participant T as telemetryd

    C->>T: kết nối
    T-->>C: hello (interval_ms, node, mac, mqtt)

    loop mỗi interval_ms
        T-->>C: sample
    end

    C->>T: get_latest
    T-->>C: reply kèm sample gần nhất
```

### Daemon tự gửi: `hello`

```json
{
    "broker": {"host": "192.168.137.10", "port": 1883},
    "daemon": "telemetryd",
    "interval_ms": 5000,
    "last_publish_ts": 1793691286913,
    "mac": "64:cf:d9:d7:21:24",
    "mqtt": "connected",
    "node": "64cfd9d72124",
    "queued": 0,
    "type": "hello",
    "version": "0.1.0"
}
```

| Field | Ý nghĩa |
|---|---|
| `interval_ms` | Chu kỳ đo |
| `node` | Device id, dùng trong topic MQTT |
| `mac` | MAC dùng để sinh `node`, `null` nếu không đọc được |
| `mqtt` | `disabled`, `connecting`, `connected`, `disconnected` |
| `broker` | Broker đang dùng, `null` khi MQTT tắt |
| `queued` | Số mẫu trong DB chưa được broker xác nhận (PUBACK), `null` khi MQTT tắt |
| `last_publish_ts` | Giờ hệ thống lúc nhận PUBACK gần nhất, `null` nếu chưa gửi được mẫu nào từ lúc daemon chạy |

Lúc khởi động, telemetryd chạy theo `--interval-ms` rồi đổi sang `sampling_period_s` khi đọc được từ settingsd (`--settings-socket`, chuỗi rỗng để tắt). telemetryd giữ kết nối với settingsd: khi `mqtt_host` khác rỗng, telemetryd dùng `mqtt_host`/`mqtt_port` thay cho `--mqtt-host`/`--mqtt-port` và chuyển broker ngay khi nhận event `changed`.

### Daemon tự gửi: event `mqtt` và `interval`

```json
{"broker": {"host": "192.168.137.10", "port": 1883}, "last_publish_ts": 1793691286913, "queued": 3, "state": "disconnected", "type": "mqtt"}
{"interval_ms": 10000, "type": "interval"}
```

`mqtt` gửi ngay khi kết nối broker đổi trạng thái, và gửi khi `queued` hoặc `last_publish_ts` đổi nhưng gộp lại tối đa một lần mỗi giây. Các field giống trong `hello`. `interval` gửi khi chu kỳ đo đổi.

### Daemon tự gửi: event `sample`

Gửi sau mỗi lần đo.

```json
{
    "errors": [],
    "humi_rh": 54.48,
    "lux": 310.47,
    "temp_c": 24.16,
    "ts": 1793691286913,
    "type": "sample"
}
```

| Field | Kiểu | Ý nghĩa |
|---|---|---|
| `ts` | int | Thời điểm đo, unix milliseconds |
| `temp_c` | number hoặc `null` | Nhiệt độ °C, làm tròn 2 chữ số |
| `humi_rh` | number hoặc `null` | Độ ẩm %RH |
| `lux` | number hoặc `null` | Ánh sáng lux |
| `errors` | array | Cảm biến lỗi trong lần đo này |

Cảm biến lỗi thì giá trị tương ứng là `null`. `error` là mô tả errno của lần đọc I2C bị lỗi.

```json
{
    "errors": [
        {
            "error": "<strerror>",
            "sensor": "sht30"
        }
    ],
    "humi_rh": null,
    "lux": 310.47,
    "temp_c": null,
    "ts": 1793691286913,
    "type": "sample"
}
```

### Lệnh `get_latest`

Lấy lần đo gần nhất.

**Client gửi**

```json
{
    "cmd": "get_latest",
    "id": 1
}
```

**Daemon trả về**

```json
{
    "cmd": "get_latest",
    "id": 1,
    "ok": true,
    "sample": {
        "errors": [],
        "humi_rh": 54.48,
        "lux": 310.47,
        "temp_c": 24.16,
        "ts": 1793691286913
    },
    "type": "reply"
}
```

`sample` có cùng field với event `sample`, không có `type`.

| `error` | Nguyên nhân |
|---|---|
| `no sample yet` | Chưa đo lần nào |

### Lệnh `set_interval`

Đổi chu kỳ đo, không lưu lại. Muốn giữ qua reboot thì client lưu `sampling_period_s` vào settingsd.

```json
{
    "cmd": "set_interval",
    "id": 2,
    "interval_ms": 10000
}
```

| `error` | Nguyên nhân |
|---|---|
| `invalid interval` | Thiếu `interval_ms`, không phải số nguyên hoặc ngoài `1000` đến `3600000` |

### Lệnh `mqtt_test`

Thử kết nối tới một broker bằng client tạm, không đổi broker đang dùng. Reply gửi khi kết nối được, khi kết nối lỗi, hoặc sau 5 giây.

```json
{"cmd": "mqtt_test", "host": "192.168.1.5", "id": 3, "port": 1883}
{"cmd": "mqtt_test", "id": 3, "ok": true, "type": "reply"}
```

| `error` | Nguyên nhân |
|---|---|
| `invalid broker` | `host` rỗng, dài quá 255 ký tự, hoặc `port` ngoài `1` đến `65535` |
| `busy` | Lượt thử trước chưa xong |
| `timeout` | Broker không trả lời trong 5 giây |
| Chuỗi khác | Lý do kết nối lỗi của libmosquitto, vd `Connection refused` |

## settingsd

Lưu các thông số người dùng đổi được.

```mermaid
sequenceDiagram
    participant C as Client
    participant S as settingsd

    C->>S: kết nối
    S-->>C: hello (settings hiện tại)

    C->>S: set brightness=50
    S-->>C: reply ok=true
    S-->>C: changed (gửi tới mọi client)
    Note over S: lưu xuống file sau 2 giây không đổi
```

| Key | Kiểu | Mặc định | Giá trị hợp lệ |
|---|---|---|---|
| `brightness` | int | `72` | `0` đến `100` |
| `auto_mode` | bool | `false` | `true`, `false` |
| `auto_dim_min` | int | `5` | `0` đến `60` |
| `sampling_period_s` | int | `5` | `1` đến `3600` |
| `temperature_unit` | string | `"C"` | `"C"`, `"F"` |
| `language` | string | `"vi"` | `"vi"`, `"en"` |
| `location` | string | `"Hanoi"` | Id thành phố do UI định nghĩa |
| `timezone` | string | `"Asia/Ho_Chi_Minh"` | Tên IANA |
| `mqtt_host` | string | `""` | Broker cho telemetryd và otad. Rỗng nghĩa là dùng `--mqtt-host` của daemon |
| `mqtt_port` | int | `1883` | `1` đến `65535` |

`location` và `timezone` tách riêng vì nhiều thành phố dùng chung một timezone.

### Daemon tự gửi: `hello`

```json
{
    "daemon": "settingsd",
    "settings": {
        "auto_dim_min": 5,
        "auto_mode": false,
        "brightness": 72,
        "language": "vi",
        "location": "Hanoi",
        "temperature_unit": "C",
        "timezone": "Asia/Ho_Chi_Minh"
    },
    "type": "hello",
    "version": "0.1.0"
}
```

### Lệnh `set`

Đổi một thông số.

**Client gửi**

```json
{
    "cmd": "set",
    "id": 2,
    "key": "brightness",
    "source": "hmi",
    "value": 50
}
```

`source` không bắt buộc, là chuỗi tối đa 16 ký tự để client tự xưng tên (`hmi`, `web`). settingsd chép nó vào event `changed`.

**Daemon trả về**

```json
{
    "cmd": "set",
    "id": 2,
    "ok": true,
    "type": "reply"
}
```

| `error` | Nguyên nhân |
|---|---|
| `unknown key` | Thiếu `key` hoặc key không có trong bảng thông số |
| `invalid value` | Thiếu `value`, sai kiểu hoặc ngoài khoảng |

### Lệnh `reset`

Đưa mọi thông số về mặc định và ghi file ngay, không chờ như `set`. Key không có trong bảng cũng bị xoá khỏi file. `mqtt_host` và `mqtt_port` được giữ nguyên, vì thiết bị không màn hình mất liên lạc nếu mất broker.

**Client gửi**

```json
{
    "cmd": "reset",
    "id": 3
}
```

**Daemon trả về** settings sau khi reset, cùng dạng với `hello`:

```json
{
    "cmd": "reset",
    "id": 3,
    "ok": true,
    "settings": {
        "auto_dim_min": 5,
        "auto_mode": false,
        "brightness": 72,
        "language": "vi",
        "location": "Hanoi",
        "temperature_unit": "C",
        "timezone": "Asia/Ho_Chi_Minh"
    },
    "type": "reply"
}
```

| `error` | Nguyên nhân |
|---|---|
| `save failed` | Không ghi được file. Giá trị trong bộ nhớ đã về mặc định và sẽ được ghi lại ở lần `set` hoặc khi dừng daemon |

`reset` cũng nhận `source` như `set`.

### Daemon tự gửi: event `changed`

Gửi tới mọi client, kể cả client vừa gửi lệnh, sau reply của `set` hoặc `reset` làm giá trị thật sự đổi. `set` đúng giá trị đang có thì không có event.

```json
{
    "keys": ["brightness"],
    "settings": { ... },
    "source": "hmi",
    "type": "changed"
}
```

| Field | Ý nghĩa |
|---|---|
| `keys` | Các key vừa đổi |
| `settings` | Toàn bộ thông số sau khi đổi, cùng dạng với `hello` |
| `source` | `source` của lệnh, `null` nếu lệnh không có |

## otad

### Luồng cài đặt

```mermaid
sequenceDiagram
    participant C as Client
    participant O as otad

    C->>O: kết nối
    O-->>C: hello (ota)

    C->>O: install
    O-->>C: state: downloading 0%
    O-->>C: reply ok=true
    loop đang tải
        O-->>C: progress: downloading n%
    end
    O-->>C: state: installing 0%
    loop đang ghi slot
        O-->>C: progress: installing n%
    end
    O-->>C: state: done 100%

    C->>O: reboot
    O-->>C: state: rebooting
    O-->>C: reply ok=true
    Note over O: hệ thống reboot, kết nối đóng
```

Reply của `install` và `reboot` chỉ báo lệnh đã được nhận, kết quả đến qua event `state`. Event `state` đầu tiên có thể đến trước reply như trong sơ đồ.

Nếu cài lỗi, event cuối là `state: failed` kèm `error`. Nếu lệnh reboot lỗi, otad quay về `state: done` kèm `error`.

### Object `ota`

Trạng thái OTA, có mặt trong `hello`, reply của `status` và mọi event.

```json
{
    "available": {
        "sha256": "075b...",
        "size": 47127040,
        "url": "http://192.168.137.10:8000/release/x-0.3.0.swu",
        "version": "0.3.0"
    },
    "error": null,
    "failed_in": null,
    "percent": 40,
    "rolled_back": null,
    "source": "server",
    "state": "downloading",
    "url": "http://192.168.137.10:8000/release/x-0.3.0.swu",
    "version": "0.3.0"
}
```

| Field | Ý nghĩa |
|---|---|
| `state` | `idle`, `downloading`, `installing`, `done`, `failed`, `rebooting` |
| `percent` | `0` đến `100` khi đang tải hoặc cài, `100` ở `done` và `rebooting`, còn lại `null` |
| `url` | url của lần cài gần nhất, `null` nếu chưa cài |
| `error` | Lỗi cài ở `failed`, hoặc lỗi lệnh reboot ở `done`. Còn lại `null` |
| `failed_in` | `download` hoặc `install` ở `failed`: lỗi xảy ra khi đang tải hay đang ghi slot. Còn lại `null` |
| `source` | `server` khi cài từ url, `file` khi cài từ file đã tải lên, `null` khi chưa cài lần nào |
| `version` | Version đang cài, `null` nếu cài theo url ngoài manifest |
| `rolled_back` | Version vừa bị U-Boot rollback, `null` nếu không có hoặc đã `dismiss_rollback` |
| `available` | Manifest bản mới hơn firmware đang chạy, `null` nếu không có |

Cài xong, otad ghi `version` vào `--pending-file`. Lần boot sau, nếu `ustate=0` mà `sw_version` khác version đó thì bản mới đã bị rollback. Cài lại đúng version đang chạy thì không phát hiện được.

`available` độc lập với `state`: ở `failed` vẫn có thể có bản mới để cài lại.

### Daemon tự gửi: `hello`

```json
{
    "daemon": "otad",
    "ota": { ... },
    "type": "hello",
    "version": "0.1.0"
}
```

### Daemon tự gửi: event

| `type` | Khi nào |
|---|---|
| `state` | `ota.state` đổi |
| `progress` | `ota.percent` đổi trong lúc tải hoặc cài |
| `available` | `ota.available` đổi, ví dụ có manifest mới qua MQTT |
| `rollback` | `ota.rolled_back` bị xoá bởi `dismiss_rollback` |
| `system` | Bản chạy thử vừa được commit. Có object `system` như reply của `status`, không có `ota` |

```json
{
    "ota": {
        ...
        "percent": 10,
        "state": "downloading"
    },
    "type": "progress"
}
```

### Lệnh `status`

Hỏi trạng thái OTA và trạng thái A/B của hệ thống.

**Client gửi**

```json
{
    "cmd": "status",
    "id": 1
}
```

**Daemon trả về**

```json
{
    "cmd": "status",
    "id": 1,
    "ok": true,
    "ota": { ... },
    "system": {
        "active_slot": "A",
        "boot_count": 0,
        "boot_limit": 3,
        "errors": [],
        "running_slot": "A",
        "sw_version": "0.2.0",
        "ustate": 0
    },
    "type": "reply"
}
```

| Field của `system` | Nguồn | Ý nghĩa |
|---|---|---|
| `sw_version` | `/etc/sw-versions` | Version firmware đang chạy |
| `running_slot` | `root=` trong `/proc/cmdline` | Slot đang chạy, `A` hoặc `B` |
| `active_slot` | U-Boot env | Slot sẽ boot lần tới |
| `ustate` | U-Boot env | `1` khi có bản chưa commit |
| `boot_count` | U-Boot env | Số lần đã boot thử |
| `boot_limit` | U-Boot env | Boot thử quá số này thì rollback |
| `errors` | | Nguồn đọc lỗi, dạng `{"source":"bootenv","error":"..."}` |

Field không đọc được có giá trị `null`. Kết hợp các field:

| Điều kiện | Ý nghĩa |
|---|---|
| `ustate=1`, `running_slot` khác `active_slot` | Đã cài xong, chờ reboot |
| `ustate=1`, `running_slot` bằng `active_slot` | Đang boot thử bản mới, chưa commit |

`ota-confirm-boot` commit mà không báo otad, nên khi khởi động ở trạng thái boot thử, otad đọc lại U-Boot env mỗi 10 giây. Khi `ustate` về `0`, otad gửi event `system` một lần rồi thôi đọc.

### Lệnh `install`

Cài firmware. Có `url` thì cài từ url đó, không có thì cài bản trong `ota.available`.

**Client gửi**

```json
{
    "cmd": "install",
    "id": 3,
    "url": "http://192.168.137.10:8000/release/x-0.3.0.swu"
}
```

**Daemon trả về**

```json
{
    "cmd": "install",
    "id": 3,
    "ok": true,
    "type": "reply"
}
```

Sau đó otad tự gửi các event `state` và `progress` như trong sơ đồ luồng cài đặt.

Cài từ file đã có trên thiết bị (webd nhận file người dùng tải lên):

```json
{"cmd": "install", "file": "/data/upload/upload.swu", "id": 4, "version": "0.3.0"}
```

`file` phải là file thường nằm ngay trong `--upload-dir`, không đi kèm `url`. `version` không bắt buộc, client đọc từ `sw-description` của file. otad xoá file khi cài xong hoặc cài lỗi. Ở chế độ này không có giai đoạn tải về, `percent` của `downloading` đứng yên tới khi SWUpdate bắt đầu ghi slot.

otad cũng theo dõi `mqtt_host`/`mqtt_port` của settingsd như telemetryd (`--settings-socket`).

### Lệnh `reboot`

Khởi động vào slot vừa cài, chỉ nhận ở `done`.

**Client gửi**

```json
{
    "cmd": "reboot",
    "id": 4
}
```

**Daemon trả về**

```json
{
    "cmd": "reboot",
    "id": 4,
    "ok": true,
    "type": "reply"
}
```

### Lệnh `dismiss_rollback`

Client đã báo rollback cho người dùng. otad xoá marker và `ota.rolled_back`, luôn trả `ok`.

### Lệnh `check`

Hỏi broker manifest mới nhất. otad subscribe lại `ota/latest` để broker gửi lại retained message, rồi trả lời khi nhận được manifest hoặc sau 5 giây nếu broker không giữ manifest nào. Manifest nhận được đi qua cùng đường với manifest thường, nên có thể kèm event `available`.

```json
{"cmd": "check", "id": 5}
{"available": {"version": "0.3.0", ...}, "cmd": "check", "id": 5, "ok": true, "type": "reply"}
```

`available` là `ota.available` sau khi kiểm tra, `null` nghĩa là đang dùng bản mới nhất.

### Lỗi

| `error` | Lệnh | Nguyên nhân |
|---|---|---|
| `no update available` | `install` | Không có url và chưa có `ota.available` |
| `invalid url` | `install` | url không phải chuỗi http(s), rỗng, có khoảng trắng hoặc dài quá 1024 ký tự |
| `invalid file` | `install` | `file` không nằm trong `--upload-dir`, không tồn tại, đi kèm `url`, hoặc `version` sai định dạng |
| `busy` | `install`, `reboot` | Đang tải hoặc cài |
| `reboot pending` | `install` | Đã cài xong, phải reboot trước |
| `trial boot` | `install` | Bản đang chạy chưa được commit |
| `no update installed` | `reboot` | Chưa cài xong bản nào |
| `already rebooting` | `reboot` | Lệnh reboot trước đang chạy |
| `mqtt unavailable` | `check` | otad chạy không có MQTT, hoặc đang mất kết nối broker |

## powerd

Thao tác nguồn của hệ thống, tách khỏi UI để UI không cần quyền root.

### Lệnh `reboot`

Chạy `--reboot-cmd` (mặc định `systemctl reboot`). Reply gửi khi lệnh chạy xong.

```json
{"cmd": "reboot", "id": 1}
{"cmd": "reboot", "id": 1, "ok": true, "type": "reply"}
```

| `error` | Nguyên nhân |
|---|---|
| `reboot failed` | Không chạy được lệnh hoặc lệnh thoát khác 0 |
| `already rebooting` | Lệnh reboot trước chưa xong |

## MQTT

```mermaid
sequenceDiagram
    participant T as telemetryd
    participant B as MQTT broker
    participant O as otad
    participant P as OTA server

    T->>B: sensornode/node/status = online (retained)
    loop mỗi lần đo
        T->>B: sensornode/node/telemetry = sample
    end
    Note over B: telemetryd mất kết nối, broker tự publish status = offline

    P->>B: ota/latest = manifest (retained)
    B->>O: manifest
    Note over O: hợp lệ và mới hơn sw_version thì gửi event available cho client
```

### telemetryd publish

| Topic | QoS | Retain | Payload |
|---|---|---|---|
| `sensornode/<node>/status` | 1 | Có | `online` khi kết nối, `offline` là Last Will |
| `sensornode/<node>/telemetry` | 1 | Không | Sample, cùng field với event `sample`, không có `type` |

```json
{
    "errors": [],
    "humi_rh": 54.48,
    "lux": 310.47,
    "temp_c": 24.16,
    "ts": 1793691286913
}
```

Sample được lưu trước rồi mới gửi. Khi mất kết nối, các sample còn thiếu được gửi lại theo thứ tự `ts` lúc kết nối lại. Giao hàng là at-least-once: phía nhận có thể thấy trùng và cần loại trùng theo cặp `(node, ts)`.

### otad subscribe

| Topic | Payload |
|---|---|
| `ota/latest` | Manifest bản firmware mới nhất, nên publish dạng retained |

```json
{
    "version": "0.3.0",
    "url": "http://192.168.137.10:8000/release/x-0.3.0.swu",
    "size": 47127040,
    "sha256": "075bcf..."
}
```

| Key | Kiểu | Bắt buộc | Điều kiện |
|---|---|---|---|
| `version` | string | Có | 1 đến 64 ký tự `[0-9A-Za-z.+_~-]`, bắt đầu bằng chữ số |
| `url` | string | Có | Như url của lệnh `install` |
| `size` | int | Không | `>= 0` |
| `sha256` | string | Không | 64 ký tự hex |

Manifest sai bị bỏ qua và otad giữ bản trước. Payload rỗng xoá bản đang giữ, nên `mosquitto_pub -r -n` dùng để gỡ manifest retained. Manifest có `version` không mới hơn `sw_version` cho kết quả `available` là `null`, trừ khi otad chạy với `--force-update`.
