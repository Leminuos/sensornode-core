# Protocol của các daemon

Tài liệu mô tả cách client (UI, webd, script) nói chuyện với các daemon của sensornode-core qua Unix domain socket.

| Daemon | Socket | Quyền | Vai trò |
|---|---|---|---|
| telemetryd | `/run/sensornode/telemetry.sock` | `sensornode` | Đọc cảm biến theo chu kỳ, lưu SQLite, publish MQTT |
| settingsd | `/run/sensornode/settings.sock` | `sensornode` | 	Lưu các thông số người dùng |
| otad | `/run/sensornode/ota.sock` | root | Cập nhật firmware A/B qua SWUpdate |
| powerd | `/run/sensornode/power.sock` | root | Thao tác nguồn |

```mermaid
flowchart LR
    UI[UI / webd]
    T[telemetryd]
    S[settingsd]
    O[otad]
    P[powerd]
    B[(MQTT broker)]

    UI <-->|telemetry.sock| T
    UI <-->|settings.sock| S
    UI <-->|ota.sock| O
    UI <-->|power.sock| P
    T -->|sampling_period_s, mqtt_host| S
    O -->|mqtt_host| S
    T -->|publish telemetry, status| B
    B -->|ota/latest| O
```

## Quy ước chung

### Quy ước đặt tên và giá trị

- Tên method, event, field và mã lỗi đều viết `snake_case`
- Method đặt theo dạng động từ hoặc động từ + danh từ: `ping`, `set_interval`, `get_state`.
- Đơn vị nằm trong tên field: `_ms` là mili giây, `_s` là giây.
- Thời điểm là unix time tính bằng mili giây, theo đồng hồ hệ thống. Tên field có hậu tố `_ts`, riêng `ts` của sample giữ tên ngắn vì dùng chung với payload MQTT.
- Field trong một section **luôn có mặt**. `null` nghĩa là không biết hoặc không áp dụng. Section không có dữ liệu thì có giá trị `null`.
- Field ngoài tài liệu này có thể được thêm sau. Client bỏ qua field nó không biết.

### Đóng khung

Mỗi message là một object JSON nằm trên một dòng, mã hoá UTF-8 và kết thúc bằng `\n` (JSON Lines). Thứ tự key trong object không có ý nghĩa.

### Ba loại message

Mọi message đều có field `type`:

| `type` | Hướng | Mục đích |
|---|---|---|
| `request` | client → daemon | Gọi một method |
| `response` | daemon → client | Trả kết quả của đúng một request |
| `event` | daemon → client | Báo trạng thái vừa đổi |

**Request**

```json
{
    "type": "request",
    "request_id": 1,
    "method": "set_interval",
    "params": {
        "interval_ms": 10000
    }
}
```

| Field | Bắt buộc | Ý nghĩa |
|---|---|---|
| `type` | Có | Luôn là `request` |
| `request_id` | Có | Định danh do client chọn. int trong khoảng 0 đến 2^31-1, hoặc string dài 1 đến 64 ký tự. Không được trùng với `request_id` của request khác đang chờ trên cùng kết nối |
| `method` | Có | Tên method |
| `params` | Không | 	Tham số của method. Bỏ qua tương đương với `{}` |

**Response**

Thành công:

```json
{
    "type": "response",
    "request_id": 1,
    "result": {}
}
```

Lỗi:

```json
{
    "type": "response",
    "request_id": 1,
    "error": "invalid_params"
}
```

| Field | Ý nghĩa |
|---|---|
| `type` | Luôn là `response` |
| `request_id` | `request_id` của request. `null` nếu request không parse được hoặc không có `request_id` hợp lệ |
| `result` | Có khi thành công. Luôn là object, có thể là `{}` nếu method không có dữ liệu trả về |
| `error` | Có khi lỗi. Chuỗi mã lỗi cố định, ví dụ `"busy"`. |

**Event**

```json
{
    "type": "event",
    "event": "sample",
    "data": {
        "ts": 1793691286913,
        "temp_c": 24.16,
        "humi_rh": 54.48,
        "lux": 310.47
    }
}
```

| Field | Ý nghĩa |
|---|---|
| `type` | Luôn là `event` |
| `event` | Tên event |
| `data` | Object nội dung của event |

### Một phiên kết nối

Mọi daemon dùng chung trình tự này:

```mermaid
sequenceDiagram
    participant C as Client
    participant D as Daemon

    C->>D: kết nối socket
    D-->>C: event hello

    C->>D: request get_state request_id=1
    D-->>C: response request_id=1, result = toàn bộ state

    Note over D: state.X đổi
    D-->>C: event X (gửi tới mọi client)

    C->>D: request foo request_id=2
    D-->>C: response request_id=2, error = unknown_method
```

1. Client kết nối, daemon gửi ngay event `hello` để báo tên và version.
2. Client gọi `get_state` để lấy trạng thái đầy đủ.
3. Từ đó, mỗi khi phần `X` của trạng thái đổi, daemon gửi event `X` tới mọi client đang kết nối. `data` của event là giá trị mới của cả phần `X` nên client chỉ cần thay phần đó và không phải tự ghép từng field.

```json
{
    "type": "event",
    "event": "hello",
    "data": {
        "daemon": "otad",
        "version": "0.1.0"
    }
}
```

Trạng thái của mỗi daemon chia thành các section, mỗi section có cấu trúc cố định. Tên event trùng với tên section mà nó cập nhật. Event nào có thêm field ngoài section thì được ghi rõ ở phần của daemon đó.

Mỗi request nhận đúng một response. Client ghép response với request bằng `request_id`, không dựa vào thứ tự vì một số method trả lời bất đồng bộ (ví dụ `reboot` của powerd chỉ trả lời khi lệnh reboot chạy xong). Event có thể đến xen giữa, kể cả trước response của chính request đã gây ra nó.

Nếu event đến trước response của `get_state`, client vẫn áp dụng event đó rồi ghi đè bằng `result` của `get_state`. Kết quả vẫn đúng, vì daemon xử lý tuần tự nên `result` không cũ hơn event đã gửi trước nó.

### Method chung

Mọi daemon đều có hai method này.

**`ping`**: kiểm tra daemon còn trả lời. `result` là `{}`.

**`get_state`**: đọc trạng thái.

```json
{
    "type": "request",
    "request_id": 1,
    "method": "get_state"
}

{
    "type": "request",
    "request_id": 2,
    "method": "get_state",
    "params": {
        "sections": ["sample"]
    }
}
```

| Param | Bắt buộc | Ý nghĩa |
|---|---|---|
| `sections` | Không | Mảng tên section cần đọc. Không có thì trả về mọi section |

`result` là object có key là tên section. `sections` không phải mảng chuỗi khác rỗng hoặc có tên section không tồn tại thì daemon trả `invalid_params`.

### Mã lỗi chung

| `error` | Nguyên nhân |
|---|---|
| `parse_error` | Dòng không phải JSON hợp lệ hoặc không phải object |
| `invalid_request` | Thiếu hoặc sai `type`, `request_id`, `method`, hoặc `request_id` đang bị trùng |
| `unknown_method` | Daemon không có method này |
| `invalid_params` | Thiếu param bắt buộc, sai kiểu hoặc ngoài khoảng |
| `busy` | Daemon đang làm việc không cho phép chạy song song |
| `internal_error` | Lỗi không lường trước trong daemon |

Một method có thể định nghĩa thêm mã lỗi riêng, được liệt kê trong mô tả method đó. Gặp mã lỗi không biết, client xử lý như một lỗi chung.

### Giới hạn kết nối

| Giới hạn | Giá trị | Vượt quá thì |
|---|---|---|
| Độ dài một dòng | 4096 byte | Daemon đóng kết nối |
| Số client cùng lúc | 16 | Client mới nhận response lỗi `busy` với `request_id` là `null` rồi bị đóng kết nối, không có `hello` |
| Dữ liệu chờ gửi cho một client | 64 KB | Daemon đóng kết nối với client đọc chậm |

Thư mục `/run/sensornode` thuộc group `sensornode` với quyền `2770`, socket có quyền `0660`. Client phải chạy với user thuộc group `sensornode`.

### Test nhanh

```bash
socat - UNIX-CONNECT:/run/sensornode/telemetry.sock
{"type":"request","request_id":1,"method":"get_state"}
```

Trên host, đặt biến môi trường `SENSORNODE_RUN_DIR` để daemon tạo socket ở thư mục khác `/run/sensornode`, khi đó không cần quyền root.

## telemetryd

Đọc cảm biến theo chu kỳ, lưu SQLite và publish MQTT.

```mermaid
sequenceDiagram
    participant C as Client
    participant T as telemetryd

    C->>T: kết nối
    T-->>C: event hello
    C->>T: get_state
    T-->>C: response (node, sampling, mqtt, sample)

    loop mỗi interval_ms
        T-->>C: event sample
    end

    Note over T: broker mất kết nối
    T-->>C: event mqtt
```

### State

```json
{
    "node": {
        "id": "64cfd9d72124",
        "mac": "64:cf:d9:d7:21:24"
    },
    "sampling": {
        "interval_ms": 5000
    },
    "mqtt": {
        "state": "connected",
        "broker": {"host": "192.168.137.10", "port": 1883},
        "queued": 0,
        "last_publish_ts": 1793691286913
    },
    "sample": {
        "ts": 1793691286913,
        "temp_c": 24.16,
        "humi_rh": 54.48,
        "lux": 310.47
    },
    "sensors": {
        "sht30": {"state": "active", "error": null},
        "bh1750": {"state": "active", "error": null}
    }
}
```

**`node`**: thông tin thiết bị, không đổi trong lúc daemon chạy nên không có event.

| Field | Kiểu | Ý nghĩa |
|---|---|---|
| `id` | string | Device id, dùng trong topic MQTT |
| `mac` | string hoặc `null` | MAC dùng để sinh `id`, `null` nếu không đọc được |

**`sampling`**

| Field | Kiểu | Ý nghĩa |
|---|---|---|
| `interval_ms` | int | Chu kỳ đo đang dùng |

**`mqtt`**

| Field | Kiểu | Ý nghĩa |
|---|---|---|
| `state` | string | `disabled`, `connecting`, `connected`, `disconnected` |
| `broker` | object hoặc `null` | `{host, port}` đang dùng, `null` khi `disabled` |
| `queued` | int hoặc `null` | Số sample trong DB chưa được broker xác nhận (PUBACK), `null` khi `disabled` |
| `last_publish_ts` | int hoặc `null` | Thời điểm nhận PUBACK gần nhất, `null` nếu chưa gửi được sample nào từ lúc daemon chạy |

**`sample`**: lần đo gần nhất, `null` khi chưa đo lần nào.

| Field | Kiểu | Ý nghĩa |
|---|---|---|
| `ts` | int | Thời điểm đo |
| `temp_c` | number hoặc `null` | Nhiệt độ °C, làm tròn 2 chữ số |
| `humi_rh` | number hoặc `null` | Độ ẩm %RH |
| `lux` | number hoặc `null` | Ánh sáng, lux |

Sample chỉ chứa số đo. Cảm biến đọc lỗi thì giá trị tương ứng là `null`: SHT30 lỗi thì `temp_c` và `humi_rh` là `null`, BH1750 lỗi thì `lux` là `null`. Payload MQTT dùng đúng dạng này.

**`sensors`**: tình trạng của từng cảm biến, mỗi key là tên cảm biến.

| Field | Kiểu | Ý nghĩa |
|---|---|---|
| `state` | string | Xem bảng bên dưới |
| `error` | string hoặc `null` | Mã lỗi của lần đọc lỗi gần nhất, chỉ có khi `state` là `error`, còn lại `null` |

| `state` | Ý nghĩa |
|---|---|
| `inactive` | Chưa hoạt động: daemon vừa khởi động, chưa mở bus hoặc chưa đọc lần nào |
| `active` | Đang hoạt động, lần đọc gần nhất thành công |
| `error` | Lần đọc gần nhất lỗi |

| `error` | Nguyên nhân |
|---|---|
| `no_device` | Cảm biến không trả lời trên bus (`ENXIO`, `EREMOTEIO`): chưa cắm, lỏng dây hoặc sai địa chỉ |
| `crc_error` | Dữ liệu đọc về sai CRC (`EBADMSG`), thường do nhiễu hoặc dây dài. Chỉ SHT30 có CRC |
| `bus_error` | Không mở được bus I2C hoặc bus lỗi (`EIO`, `ETIMEDOUT`, ...) |

errno của lần đọc I2C lỗi được ghi trong journal của telemetryd.

### Events

| `event` | `data` | Khi nào |
|---|---|---|
| `sampling` | Section `sampling` | Chu kỳ đo đổi |
| `mqtt` | Section `mqtt` | Ngay khi `state` hoặc `broker` đổi. Khi chỉ `queued` hoặc `last_publish_ts` đổi thì gộp lại, tối đa một event mỗi giây |
| `sample` | Section `sample` | Sau mỗi lần đo |
| `sensors` | Section `sensors` | `state` của cảm biến đổi, ví dụ cảm biến vừa lỗi, vừa đọc lại được hoặc chuyển từ lỗi này sang lỗi khác. Các lần đo liên tiếp cùng tình trạng thì không gửi |

```json
{
    "type": "event",
    "event": "mqtt",
    "data": {
        "state": "disconnected",
        "broker": {
            "host": "192.168.137.10",
            "port": 1883
        },
        "queued": 3,
        "last_publish_ts": 1793691286913
    }
}

{
    "type": "event",
    "event": "sampling",
    "data": {
        "interval_ms": 10000
    }
}

{
    "type": "event",
    "event": "sensors",
    "data": {
        "sht30": {
            "state": "error",
            "error": "no_device"
        },
        "bh1750": {
            "state": "active",
            "error": null
        }
    }
}
```

### Method `set_interval`

Đổi chu kỳ đo. Giá trị không được lưu lại, nếu muốn giữ qua reboot thì client đặt `sampling_period_s` ở settingsd.

```json
{
    "type": "request",
    "request_id": 2,
    "method": "set_interval",
    "params": {
        "interval_ms": 10000
    }
}

{
    "type": "response",
    "request_id": 2,
    "result": {}
}
```

| Param | Kiểu | Bắt buộc | Giá trị hợp lệ |
|---|---|---|---|
| `interval_ms` | int | Có | `1000` đến `3600000` |

Lỗi: `invalid_params`. Nếu chu kỳ thật sự đổi, telemetryd gửi event `sampling`.

### Vận hành

Lúc khởi động, telemetryd chạy theo `--interval-ms` rồi đổi sang `sampling_period_s` khi đọc được từ settingsd. telemetryd giữ kết nối với settingsd: khi `mqtt_host` khác rỗng thì dùng `mqtt_host`/`mqtt_port` thay cho `--mqtt-host`/`--mqtt-port` và chuyển broker ngay khi nhận event `settings`.

## settingsd

Lưu các thông số người dùng đổi được.

```mermaid
sequenceDiagram
    participant C as Client
    participant S as settingsd

    C->>S: kết nối
    S-->>C: event hello
    C->>S: get_state
    S-->>C: response (settings)

    C->>S: set brightness=50
    S-->>C: response result={}
    S-->>C: event settings (gửi tới mọi client)
    Note over S: ghi xuống file sau 2 giây không đổi
```

### Thông số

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
| `mqtt_host` | string | `""` | Broker cho telemetryd và otad. Rỗng nghĩa là daemon dùng `--mqtt-host` của nó |
| `mqtt_port` | int | `1883` | `1` đến `65535` |

`location` và `timezone` tách riêng vì nhiều thành phố dùng chung một timezone.

### State

```json
{
    "settings": {
        "values": {
            "auto_dim_min": 5,
            "auto_mode": false,
            "brightness": 72,
            "language": "vi",
            "location": "Hanoi",
            "mqtt_host": "",
            "mqtt_port": 1883,
            "sampling_period_s": 5,
            "temperature_unit": "C",
            "timezone": "Asia/Ho_Chi_Minh"
        }
    }
}
```

**`settings`**

| Field | Ý nghĩa |
|---|---|
| `values` | Object chứa mọi key trong bảng thông số |

### Events

```json
{
    "type": "event",
    "event": "settings",
    "data": {
        "values": {
            "brightness": 50,
            "auto_mode": false
        },
        "source": "hmi"
    }
}
```

Event không liệt kê key nào vừa đổi, client tự so `values` mới với bản đang giữ. `source` giúp client bỏ qua event do chính nó gây ra: khi người dùng kéo thanh trượt nhanh, event của giá trị cũ đến trễ không được ghi đè lên giá trị đang kéo.

Event được gửi tới mọi client, kể cả client vừa gọi method và đến sau response. `set` hoặc `set_many` với đúng giá trị đang có thì không có event.

### Method `set`

Đổi một thông số.

```json
{
    "type": "request",
    "request_id": 2,
    "method": "set",
    "params": {
        "key": "brightness",
        "value": 50,
        "source": "hmi"
    }
}

{
    "type": "response",
    "request_id": 2,
    "result": {}
}
```

| Param | Kiểu | Bắt buộc | Ý nghĩa |
|---|---|---|---|
| `key` | string | Có | Key trong bảng thông số |
| `value` | tuỳ key | Có | Giá trị mới, đúng kiểu và khoảng của key |
| `source` | string | Không | Tối đa 16 ký tự, để client tự xưng tên (`hmi`, `web`). settingsd chép nó vào event `settings` |

| `error` | Nguyên nhân |
|---|---|
| `unknown_key` | `key` không có trong bảng thông số |
| `invalid_params` | Thiếu `key` hoặc `value`, `value` sai kiểu hoặc ngoài khoảng, `source` dài quá 16 ký tự |

Giá trị mới được ghi xuống file sau 2 giây không có thay đổi nào khác, và khi daemon dừng.

### Method `set_many`

Đổi nhiều thông số trong một lần. settingsd kiểm tra mọi key trước: có một key sai thì không key nào bị đổi. Chỉ gửi một event `settings` cho cả lần đổi.

```json
{
    "type": "request",
    "request_id": 3,
    "method": "set_many",
    "params": {
        "values": {
            "mqtt_host": "192.168.1.10",
            "mqtt_port": 1884
        },
        "source": "web"
    }
}

{
    "type": "response",
    "request_id": 3,
    "result": {}
}
```

| Param | Kiểu | Bắt buộc | Ý nghĩa |
|---|---|---|---|
| `values` | object | Có | Key và giá trị mới, ít nhất một key. Mỗi giá trị theo quy tắc như `set` |
| `source` | string | Không | Như `source` của `set` |

| `error` | Nguyên nhân |
|---|---|
| `unknown_key` | Có key không nằm trong bảng thông số |
| `invalid_params` | `values` không phải object hoặc rỗng, có giá trị sai kiểu hoặc ngoài khoảng, `source` dài quá 16 ký tự |

### Method `reset`

Đưa mọi thông số về mặc định và ghi file ngay. Key không có trong bảng cũng bị xoá khỏi file. `mqtt_host` và `mqtt_port` được giữ nguyên, vì thiết bị không màn hình sẽ mất liên lạc nếu mất broker.

```json
{"type": "request", "request_id": 3, "method": "reset", "params": {"source": "web"}}
```

| Param | Kiểu | Bắt buộc | Ý nghĩa |
|---|---|---|---|
| `source` | string | Không | Như `source` của `set` |

`result` là section `settings` sau khi reset:

```json
{
    "type": "response",
    "request_id": 3,
    "result": {
        "values": {
            "auto_dim_min": 5,
            "auto_mode": false,
            "brightness": 72,
            "language": "vi",
            "location": "Hanoi",
            "mqtt_host": "192.168.137.10",
            "mqtt_port": 1883,
            "sampling_period_s": 5,
            "temperature_unit": "C",
            "timezone": "Asia/Ho_Chi_Minh"
        }
    }
}
```

| `error` | Nguyên nhân |
|---|---|
| `invalid_params` | `source` sai |
| `save_failed` | Không ghi được file. Giá trị trong bộ nhớ đã về mặc định, event `settings` vẫn được gửi, và file sẽ được ghi lại ở lần `set` sau hoặc khi daemon dừng |

## otad

Kiểm tra và cài firmware qua SWUpdate, theo dõi trạng thái A/B của U-Boot.

### Luồng cài đặt

```mermaid
sequenceDiagram
    participant C as Client
    participant O as otad

    C->>O: kết nối
    O-->>C: event hello
    C->>O: get_state
    O-->>C: response (ota, manifest, rollback, system, mqtt)

    C->>O: install
    O-->>C: event ota: downloading 0%
    O-->>C: response result={}
    loop đang tải
        O-->>C: event ota: downloading n%
    end
    loop đang ghi slot
        O-->>C: event ota: installing n%
    end
    O-->>C: event ota: installed
    O-->>C: event manifest: null

    C->>O: reboot
    O-->>C: event ota: rebooting
    O-->>C: response result={}
    Note over O: hệ thống reboot, kết nối đóng
```

### State

```json
{
    "ota": {
        "state": "downloading",
        "percent": 40,
        "source": "server",
        "version": "0.3.0",
        "url": "http://192.168.137.10:8000/release/x-0.3.0.swu",
        "error": null
    },
    "manifest": {
        "version": "0.3.0",
        "url": "http://192.168.137.10:8000/release/x-0.3.0.swu",
        "size": 47127040,
        "sha256": "075b5f6c0d3c1e8a9f2b7d4e6a1c3b5d7e9f0a2b4c6d8e0f1a3b5c7d9e1f2a3b"
    },
    "rollback": null,
    "system": {
        "sw_version": "0.2.0",
        "running_slot": "A",
        "active_slot": "A",
        "ustate": 0,
        "boot_count": 0,
        "boot_limit": 3
    },
    "mqtt": {
        "state": "connected"
    }
}
```

**`ota`**: lần cài gần nhất, từ lúc tải tới lúc reboot.

| Field | Kiểu | Ý nghĩa |
|---|---|---|
| `state` | enum | `idle`, `downloading`, `download_failed`, `installing`, `install_failed`, `installed`, `rebooting` |
| `percent` | int hoặc `null` | - `0` đến `100` ở `downloading` hoặc `installing`.<br>- `100` ở `installed` và `rebooting`.<br>- `null` ở các state còn lại |
| `source` | string hoặc `null` | - `server` khi cài từ url.<br>- `file` khi cài từ file đã tải lên.<br>- `null` khi chưa cài lần nào hoặc không biết |
| `version` | string hoặc `null` | Version đang cài, `null` nếu không biết, ví dụ khi cài từ URL nằm ngoài manifest |
| `url` | string hoặc `null` | URL của lần cài gần nhất. `null` nếu chưa cài hoặc cài từ file |
| `error` | string hoặc `null` | Mã lỗi của lỗi gần nhất, `null` khi không có lỗi |

Mã lỗi phụ thuộc vào state. Dòng `ERROR` của SWUpdate và output của lệnh reboot được ghi trong journal của otad.

**Ở `download_failed`**: lỗi xảy ra trước khi SWUpdate bắt đầu ghi slot.

| `error` | Nguyên nhân | Người dùng nên làm gì |
|---|---|---|
| `network_error` | Không kết nối được server: sai host, DNS lỗi, bị từ chối kết nối, hết thời gian chờ, hoặc mất mạng giữa chừng | Kiểm tra mạng và địa chỉ server rồi thử lại |
| `http_error` | Server trả mã HTTP lỗi, ví dụ `404` khi file không còn trên server | Kiểm tra url hoặc manifest trên server |
| `unknown` | SWUpdate thoát lỗi khi đang tải nhưng không phân loại được | Xem journal |

**Ở `install_failed`**: lỗi xảy ra khi SWUpdate kiểm tra hoặc ghi image. Slot đang chạy không bị ảnh hưởng.

| `error` | Nguyên nhân | Người dùng nên làm gì |
|---|---|---|
| `invalid_image` | File không phải `.swu` hợp lệ: hỏng, thiếu dữ liệu, hoặc `sw-description` sai | Tải lại hoặc build lại file |
| `signature_error` | Chữ ký của `sw-description` sai hoặc ký bằng key khác key trong image | Dùng file ký bằng đúng key |
| `checksum_error` | sha256 của một image trong file không khớp `sw-description` | Tải lại file |
| `incompatible` | File dành cho phần cứng hoặc slot khác (`hardware-compatibility`) | Dùng file build cho thiết bị này |
| `write_error` | Ghi vào slot dự phòng lỗi (lỗi eMMC, phân vùng không tồn tại, hết chỗ) | Xem journal; lỗi lặp lại thì kiểm tra eMMC |
| `start_failed` | Không chạy được SWUpdate. Khi cài từ file, đây cũng là lỗi đầu tiên có thể gặp vì không có giai đoạn tải | Kiểm tra service `swupdate` |
| `unknown` | SWUpdate thoát lỗi khi đang ghi slot nhưng không phân loại được | Xem journal |

**Ở `installed`**: chỉ có khi lệnh reboot lỗi.

| `error` | Nguyên nhân | Người dùng nên làm gì |
|---|---|---|
| `reboot_failed` | Lệnh reboot không chạy được hoặc thoát khác 0 | Gọi `reboot` lại, hoặc khởi động lại bằng tay |

Client hiển thị thông báo theo mã lỗi. Gặp mã chưa biết thì xử lý như `unknown`, vì danh sách này có thể được thêm mã mới.

otad đổi dòng `ERROR` của SWUpdate thành mã lỗi theo từ khoá (mã HTTP, lỗi mạng của curl, lỗi verify chữ ký hoặc hash, lỗi của handler); dòng không khớp mẫu nào cho mã `unknown`. State suy ra từ mã lỗi: `network_error` và `http_error` là `download_failed`, các mã khác là `install_failed`, riêng `unknown` theo giai đoạn đang chạy lúc lỗi.

**`manifest`**: bản firmware mới hơn bản đang chạy, nhận qua MQTT. `null` khi không có.

| Field | Kiểu | Ý nghĩa |
|---|---|---|
| `version` | string | Version của bản mới |
| `url` | string | url của file `.swu`, `install` không có param sẽ cài từ url này |
| `size` | int hoặc `null` | Kích thước file `.swu` (byte), `null` khi manifest không ghi |
| `sha256` | string hoặc `null` | sha256 của file `.swu`, 64 ký tự hex chữ thường, `null` khi manifest không ghi |

**`rollback`**: bản vừa bị U-Boot rollback. `null` khi không có hoặc đã gọi `dismiss_rollback`.

| Field | Kiểu | Ý nghĩa |
|---|---|---|
| `version` | string | Version đã bị rollback |

**`system`**: trạng thái A/B, đọc lại mỗi lần gọi `get_state`.

| Field | Nguồn | Ý nghĩa |
|---|---|---|
| `sw_version` | `/etc/sw-versions` | Version firmware đang chạy |
| `running_slot` | `sensornode.slot=` trong `/proc/cmdline`, do U-Boot ghi | Slot đang chạy, `A` hoặc `B` |
| `boot_state` | Suy ra từ các field khác | Xem bảng bên dưới |
| `active_slot` | U-Boot env | Slot sẽ boot lần tới |
| `ustate` | U-Boot env | `1` khi có bản chưa commit |
| `boot_count` | U-Boot env | Số lần đã boot thử |
| `boot_limit` | U-Boot env | Boot thử quá số này thì U-Boot rollback |

| `boot_state` | Điều kiện | Ý nghĩa |
|---|---|---|
| `committed` | `ustate = 0` | Hệ thống ổn định |
| `pending_reboot` | `ustate = 1`, `running_slot ≠ active_slot` | Đã cài xong, chờ reboot |
| `trial` | `ustate = 1`, `running_slot = active_slot` | Đang boot thử bản mới, chưa commit |

**`mqtt`**

| Field | Kiểu | Ý nghĩa |
|---|---|---|
| `state` | string | `disabled` khi otad chạy không có broker, `connected`, `disconnected` |

### Trạng thái của `ota`

```mermaid
stateDiagram-v2
    [*] --> idle
    [*] --> installed: khởi động khi đang chờ reboot
    idle --> downloading: install (url hoặc manifest)
    idle --> installing: install (file)
    download_failed --> downloading: install (url hoặc manifest)
    download_failed --> installing: install (file)
    install_failed --> downloading: install (url hoặc manifest)
    install_failed --> installing: install (file)
    downloading --> installing: tải xong
    downloading --> download_failed: lỗi tải
    installing --> installed: ghi slot xong
    installing --> install_failed: lỗi ghi slot
    installed --> rebooting: reboot
    rebooting --> installed: lệnh reboot lỗi
    rebooting --> [*]: hệ thống khởi động lại
```

### Events

```json
{
    "type": "event",
    "event": "ota",
    "data": {
        "state": "downloading",
        "percent": 40,
        "source": "server",
        "version": "0.3.0",
        "url": "http://192.168.137.10:8000/release/x-0.3.0.swu",
        "error": null
    }
}

{
    "type": "event",
    "event": "ota",
    "data": {
        "state": "download_failed",
        "percent": null,
        "source": "server",
        "version": "0.3.0",
        "url": "http://192.168.137.10:8000/release/x-0.3.0.swu",
        "error": "network_error"
    }
}

{
    "type": "event",
    "event": "ota",
    "data": {
        "state": "installed",
        "percent": 100,
        "source": "file",
        "version": "2.0.0",
        "url": null,
        "error": "reboot_failed"
    }
}

{
    "type": "event",
    "event": "manifest",
    "data": null
}

{
    "type": "event",
    "event": "rollback",
    "data": null
}
```

`data` của event `manifest` và `rollback` là `null` khi section là `null`.

### Method `install`

Cài firmware. Có ba dạng:

```json
{
    "type": "request",
    "request_id": 3,
    "method": "install"
}

{
    "type": "request",
    "request_id": 4,
    "method": "install",
    "params": {
        "url": "http://192.168.137.10:8000/release/x-0.3.0.swu"
    }
}

{
    "type": "request",
    "request_id": 5,
    "method": "install",
    "params": {
        "file": "/data/upload/upload.swu",
        "version": "0.3.0"
    }
}

{
    "type": "response",
    "request_id": 3,
    "result": {}
}
```

| Dạng | Param | Ý nghĩa |
|---|---|---|
| Theo manifest | không có | Cài bản trong section `manifest` |
| Từ url | `url` | Cài từ url http(s), 1 đến 1024 ký tự, không có khoảng trắng |
| Từ file | `file`, `version` (không bắt buộc) | Cài file đã có trên thiết bị (webd nhận file người dùng tải lên). `file` phải là file thường nằm ngay trong `--upload-dir`; `version` do client đọc từ `sw-description` của file |

`url` và `file` không được đi cùng nhau. Khi cài từ file, otad bỏ qua giai đoạn `downloading` và xoá file khi cài xong hoặc cài lỗi.

| `error` | Nguyên nhân |
|---|---|
| `invalid_params` | `url` sai, `file` không hợp lệ hoặc không nằm trong `--upload-dir`, `version` sai định dạng, có cả `url` lẫn `file` |
| `no_update` | Không có param và section `manifest` là `null` |
| `busy` | Đang `downloading` hoặc `installing` |
| `reboot_pending` | Đang `installed` hoặc `rebooting`, phải reboot trước |
| `trial_boot` | Bản đang chạy chưa được commit |

### Method `reboot`

Khởi động vào slot vừa cài. Chỉ nhận khi `ota.state` là `installed`.

```json
{
    "type": "request",
    "request_id": 6,
    "method": "reboot"
}

{
    "type": "response",
    "request_id": 6,
    "result": {}
}
```

| `error` | Nguyên nhân |
|---|---|
| `nothing_installed` | `ota.state` là `idle`, `download_failed` hoặc `install_failed` |
| `busy` | Đang `downloading` hoặc `installing` |
| `already_rebooting` | `ota.state` đã là `rebooting` |

### Method `dismiss_rollback`

Client đã báo rollback cho người dùng. otad xoá marker và đặt `rollback` về `null`, gửi event `rollback` nếu trước đó có rollback. Luôn trả `result` là `{}`.

### Vận hành

**Phát hiện rollback.** Cài xong, otad ghi version vào `--pending-file`. Lần boot sau, nếu `ustate=0` mà `sw_version` khác version đó thì bản mới đã bị rollback. Cài lại đúng version đang chạy thì không phát hiện được.

**Commit bản boot thử.** `ota-confirm-boot` commit mà không báo otad. Vì vậy khi khởi động ở trạng thái boot thử, otad đọc lại U-Boot env mỗi 10 giây; khi `ustate` về `0`, otad gửi event `system` một lần rồi thôi đọc.

**Kiểm tra bản cập nhật.** Gọi `get_state` với `{"sections": ["manifest", "mqtt"]}`. otad subscribe `ota/latest` mỗi lần nối broker và nhận ngay mọi manifest mới, nên khi `mqtt.state` là `connected` thì `manifest` là bản mới nhất trên server; còn lại thì `manifest` có thể đã cũ.

**Broker.** otad theo dõi `mqtt_host`/`mqtt_port` của settingsd như telemetryd.

## powerd

Thao tác nguồn của hệ thống, tách khỏi UI để UI không cần quyền root.

### State

```json
{
    "power": {
        "state": "idle"
    }
}
```

**`power`**

| Field | Kiểu | Ý nghĩa |
|---|---|---|
| `state` | string | `idle`, hoặc `rebooting` khi lệnh reboot đang chạy |

### Events

| `event` | `data` | Khi nào |
|---|---|---|
| `power` | Section `power` | `state` đổi |

### Method `reboot`

Chạy `--reboot-cmd` (mặc định `systemctl reboot`). Response được gửi khi lệnh chạy xong.

```json
{
    "type": "request",
    "request_id": 1,
    "method": "reboot"
}

{
    "type": "response",
    "request_id": 1,
    "result": {}
}
```

| `error` | Nguyên nhân |
|---|---|
| `reboot_failed` | Không chạy được lệnh hoặc lệnh thoát khác 0; output của lệnh được ghi trong journal |
| `already_rebooting` | Lệnh reboot trước chưa xong |

## MQTT

MQTT là hợp đồng với broker, server OTA và phía nhận dữ liệu, độc lập với protocol socket ở trên.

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
    Note over O: hợp lệ và mới hơn sw_version thì gửi event manifest cho client
```

### telemetryd publish

| Topic | QoS | Retain | Payload |
|---|---|---|---|
| `sensornode/<node>/status` | 1 | Có | `online` khi kết nối, `offline` là Last Will |
| `sensornode/<node>/telemetry` | 1 | Không | Sample, cùng dạng với section `sample` của telemetryd |

```json
{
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
    "sha256": "075b5f6c0d3c1e8a9f2b7d4e6a1c3b5d7e9f0a2b4c6d8e0f1a3b5c7d9e1f2a3b"
}
```

| Key | Kiểu | Bắt buộc | Điều kiện |
|---|---|---|---|
| `version` | string | Có | 1 đến 64 ký tự `[0-9A-Za-z.+_~-]`, bắt đầu bằng chữ số |
| `url` | string | Có | Như `url` của method `install` |
| `size` | int | Không | `>= 0` |
| `sha256` | string | Không | Đúng 64 ký tự hex, otad đổi về chữ thường |

Key khác bị bỏ qua. Manifest sai, hoặc có `version` không mới hơn `sw_version`, làm otad bỏ bản đang giữ (section `manifest` thành `null`). Payload rỗng cũng xoá bản đang giữ, nên dùng `mosquitto_pub -r -n` để gỡ manifest retained. Với `--force-update`, mọi manifest hợp lệ đều được giữ mà không so version.
