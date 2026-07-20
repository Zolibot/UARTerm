# AIS DataLog — Спецификация проекта

## 1. Обзор

Система сбора, хранения и визуализации AIS данных от нескольких источников (Ship). Каждый источник публикует RAW NMEA AIS строки в MQTT брокер. Сервер декодирует, сохраняет в PostgreSQL и транслирует через WebSocket. Клиент (GUI/CLI) отображает данные и передаёт RAW NMEA в OpenCPN через локальный TCP порт.

## 2. Архитектура

```
M5 Cardputer(s) ──MQTT+TLS──► Server (45.95.202.85)
  (source_id)        │
                     │ topic: aisdatalog/raw/<source_id>
               ┌─────┴─────┐
               │ PostgreSQL │
               │  Mosquitto │
               │  FastAPI   │
               │  Nginx     │
               └─────┬─────┘
                     │ WebSocket + REST
               ┌─────▼─────┐
               │ PySide6   │
               │  Client   │
               └─────┬─────┘
                     │ RAW NMEA TCP (127.0.0.1:10110)
               ┌─────▼─────┐
               │  OpenCPN  │
               └───────────┘
```

### Компоненты

| Компонент | Технология | Роль |
|-----------|-----------|------|
| Ship (M5 Cardputer) | MQTT over TLS | Отправляет NMEA строки |
| Mosquitto | MQTT Broker v2 | Принимает и хранит сообщения |
| FastAPI | Python 3.12 | REST API + WebSocket + AIS декодер |
| PostgreSQL | 16 Alpine | Хранение сообщений и судов |
| Nginx | Alpine | TLS терминирование, прокси |
| GUI Client | PySide6 | Десктопное приложение |
| CLI Client | asyncio | Командная строка |
| OpenCPN | 5.14.0 | Отображение на карте |

## 3. Сервер

### 3.1 Доступ

| Параметр | Значение |
|----------|----------|
| IP | 45.95.202.85 |
| Домен | aisdatalog.freedynamicdns.org |
| SSH пользователь | root |
| SSH пароль | e0WEYfn8GC2X |
| SSH ключ | `~/.ssh/aisdatalog_server` |
| SSH порт | 22 |
| Путь проекта | `/root/server/` |

### 3.2 Развёртывание

Стек запускается через Docker Compose:

```bash
cd /root/server
docker compose up -d --build
```

После обновления файлов в `./app/` нужно перезапустить FastAPI:

```bash
docker compose restart fastapi
```

После обновления статической страницы (`./app/static/index.html`) — тоже restart fastapi (страница загружается в память при старте).

### 3.3 Компоненты Docker

| Сервис | Порты | Образ |
|--------|-------|-------|
| postgres | — | postgres:16-alpine |
| mosquitto | 8883 (TLS), 1883 (internal) | eclipse-mosquitto:2 |
| fastapi | 8000 (internal) | сборка из Dockerfile |
| nginx | 80, 443 | nginx:alpine |

### 3.4 Dockerfile

```dockerfile
FROM python:3.12-slim
WORKDIR /app
COPY requirements.txt .
RUN pip install --no-cache-dir -i https://pypi.tuna.tsinghua.edu.cn/simple -r requirements.txt
COPY app/ .
EXPOSE 8000
CMD ["uvicorn", "main:app", "--host", "0.0.0.0", "--port", "8000", "--log-level", "info"]
```

---

## 4. Отправка данных (MQTT)

### 4.1 Как отправить данные на сервер

Любое устройство может отправлять AIS NMEA строки в MQTT брокер. Данные должны публиковаться в топик `aisdatalog/raw/<source_id>`, где `<source_id>` — уникальный идентификатор источника (например, `m5-001`, `helena`, `tavayza`).

### 4.2 Параметры MQTT подключения

| Параметр | Значение |
|----------|----------|
| Хост | `aisdatalog.freedynamicdns.org` |
| Порт (TLS) | **8883** |
| Порт (plain) | 1883 (внутренний, не доступен снаружи) |
| Пользователь | `m5_cardputer` |
| Пароль | `<MQTT_PASSWORD>` |
| Топик | `aisdatalog/raw/<source_id>` |
| QoS | 1 |

> Реальный пароль не хранится в репозитории — смотрите приватный файл `MQTTSecrets.h` (шаблон: `MQTTSecrets.h.example`).

### 4.3 Сертификаты TLS

Для подключения к порту 8883 необходим TLS с проверкой сервера. Можно использовать Let's Encrypt (доверенный CA, сертификат выдаётся автоматически). Клиентский сертификат не обязателен.

Сертификаты находятся в репозитории:
- `certs/ca.crt` — корневой сертификат
- `certs/client.crt` — клиентский сертификат (если нужен)
- `certs/client.key` — ключ клиента

На сервере сертификаты хранятся в `/etc/letsencrypt/live/aisdatalog.freedynamicdns.org/`.

### 4.4 Формат сообщения

Каждое сообщение — одна RAW NMEA AIS строка (текст, ASCII). Строка должна начинаться с `!AIVDM` или `!AIVDO`.

Примеры:
```
!AIVDM,1,1,,A,15Mq3f0P00@9fI8`D3Qf@0@<4wS,0*59
!AIVDO,1,1,,A,15N7h`P0P?wf0OThiaj3f?wP00<06,0*47
!AIVDM,2,1,9,B,53P5C5P00009f@<tD4p@<5u8000000000000S01T0M3L5ThCH0CQA,0*3A
!AIVDM,2,2,9,B,@0000000000,2*34
```

### 4.5 Особенности

- **AIVDO** — сообщение от *собственного* судна источника. Сервер автоматически помечает судно как `is_own=True` для данного `source_id`.
- **AIVDM** — сообщения от *других* судов. `is_own=False`.
- Если в NMEA строке нет координат (lat/lon), запись судна в БД не создаётся.
- Из поля `destination` автоматически удаляются символы `@` (padding).
- Если `source_id` не указан (топик `aisdatalog/raw`), используется значение `"default"`.

### 4.6 Эмулятор

В репозитории есть скрипт `emulate_m5.py` для отправки тестовых данных:

```bash
# Установка зависимостей
pip install aiomqtt pyais

# Отправка данных с идентификатором источника
python emulate_m5.py --source-id helena --data-file data/001_mode3.log

# Свои параметры
python emulate_m5.py \
  --source-id my-boat \
  --data-file data/aisdata.txt \
  --batch 10 \
  --delay 0.5 \
  --limit 5000

# Отключить TLS (для локального брокера)
python emulate_m5.py --no-tls --source-id test --port 1883
```

Параметры эмулятора:

| Параметр | По умолчанию | Описание |
|----------|-------------|----------|
| `--host` | `aisdatalog.freedynamicdns.org` | Хост MQTT брокера |
| `--port` | 8883 | Порт |
| `--source-id` | — | ID источника (обязательно для multi-source) |
| `--user` | `m5_cardputer` | MQTT пользователь |
| `--password` | `<MQTT_PASSWORD>` | MQTT пароль |
| `--data-file` | `data/aisdata.txt` | Файл с NMEA данными |
| `--batch` | 10 | Строк в одной пачке |
| `--delay` | 0.5 | Секунд между пачками |
| `--limit` | 0 (все) | Максимум строк для отправки |
| `--no-tls` | — | Отключить TLS |

### 4.7 Зависимости для отправки (Python)

```
aiomqtt>=2.2.0
pyais>=3.1.0
```

### 4.8 Альтернативные способы отправки

Любой MQTT клиент может публиковать сообщения:

**mosquitto_pub:**
```bash
mosquitto_pub -h aisdatalog.freedynamicdns.org -p 8883 \
  -u m5_cardputer -P <MQTT_PASSWORD> \
  -t "aisdatalog/raw/my-source" \
  --cafile certs/ca.crt \
  -m '!AIVDM,1,1,,A,15Mq3f0P00@9fI8`D3Qf@0@<4wS,0*59'
```

**ESP32 / M5 Cardputer (Arduino):**
```cpp
#include <WiFi.h>
#include <PubSubClient.h>
#include <WiFiClientSecure.h>

WiFiClientSecure espClient;
PubSubClient client(espClient);

void setup() {
  client.setServer("aisdatalog.freedynamicdns.org", 8883);
  client.connect("m5-cardputer", "m5_cardputer", "<MQTT_PASSWORD>");
}

void loop() {
  client.loop();
  // Публикация AIS строки
  client.publish("aisdatalog/raw/m5-001", "!AIVDM,...");
}
```

---

## 5. API Документация

### 5.1 Базовый URL

```
https://aisdatalog.freedynamicdns.org
```

### 5.2 Эндпоинты

#### `GET /api/sources`

Список активных источников данных с информацией об их собственном судне.

**Параметры:**
| Параметр | Тип | Описание |
|----------|-----|----------|
| `active` | bool (query) | Только источники, активные в последние 60с |

**Пример:**
```
GET /api/sources
GET /api/sources?active=true
```

**Ответ:**
```json
[
  {
    "source_id": "helena",
    "mmsi": 273256000,
    "name": "HELENA",
    "callsign": "UBLD",
    "ship_type": "70",
    "imo": 1234567,
    "lat": 44.61668,
    "lon": 37.58333,
    "speed": 10.2,
    "course": 180.5,
    "heading": 179.0,
    "nav_status": "0",
    "destination": "NOVOROSSIYSK",
    "draught": 8.5,
    "dim_bow": 100,
    "dim_stern": 30,
    "dim_port": 15,
    "dim_starboard": 15,
    "updated_at": "2026-07-03T12:34:56+00:00"
  }
]
```

---

#### `GET /api/vessels`

Список судов в базе данных.

**Параметры:**
| Параметр | Тип | Описание |
|----------|-----|----------|
| `active` | bool (query) | Только активные в последние 60с |
| `source` | string (query) | Фильтр по source_id |
| `own` | bool (query) | Фильтр по is_own (true/false) |

**Примеры:**
```
GET /api/vessels
GET /api/vessels?active=true
GET /api/vessels?source=helena
GET /api/vessels?own=true
GET /api/vessels?source=tavayza&own=true
```

**Ответ:**
```json
[
  {
    "mmsi": 273256000,
    "name": "HELENA",
    "ship_type": "70",
    "callsign": "UBLD",
    "imo": 1234567,
    "is_own": true,
    "lat": 44.61668,
    "lon": 37.58333,
    "speed": 10.2,
    "course": 180.5,
    "heading": 179.0,
    "nav_status": "0",
    "updated_at": "2026-07-03T12:34:56+00:00"
  }
]
```

---

#### `GET /api/history/{mmsi}`

История сообщений для судна по MMSI.

**Параметры:**
| Параметр | Тип | Описание |
|----------|-----|----------|
| `limit` | int (query, max 200) | Количество сообщений (default: 50) |
| `after` | ISO timestamp (query) | Повтор с указанного времени |
| `source` | string (query) | Фильтр по source_id |

**Примеры:**
```
GET /api/history/273256000
GET /api/history/273256000?limit=10
GET /api/history/273256000?after=2026-07-03T12:00:00
GET /api/history/273256000?source=helena
```

**Ответ:**
```json
[
  {
    "id": 12345,
    "mmsi": 273256000,
    "source_id": "helena",
    "timestamp": "2026-07-03T12:34:56+00:00",
    "raw_nmea": "!AIVDM,...",
    "lat": 44.61668,
    "lon": 37.58333,
    "speed": 10.2,
    "course": 180.5,
    "heading": 179.0,
    "nav_status": "0"
  }
]
```

---

#### `GET /api/latest/{mmsi}`

Последняя позиция судна по MMSI.

**Параметры:**
| Параметр | Тип | Описание |
|----------|-----|----------|
| `source` | string (query) | Фильтр по source_id |

**Примеры:**
```
GET /api/latest/273256000
GET /api/latest/273256000?source=helena
```

**Ответ:**
```json
{
  "id": 12345,
  "mmsi": 273256000,
  "source_id": "helena",
  "timestamp": "2026-07-03T12:34:56+00:00",
  "raw_nmea": "!AIVDM,...",
  "lat": 44.61668,
  "lon": 37.58333,
  "speed": 10.2,
  "course": 180.5,
  "heading": 179.0,
  "nav_status": "0"
}
```

Если данных нет:
```json
{"error": "No position data for this MMSI"}
```

---

#### `GET /health`

Проверка работоспособности сервера.

**Ответ:**
```json
{"status": "ok"}
```

---

#### `GET /`

Стартовая страница (HTML).

---

### 5.3 WebSocket

#### `wss://aisdatalog.freedynamicdns.org/ws/stream`

Real-time поток AIS сообщений. Сервер отправляет JSON при каждом новом сообщении от любого источника.

**Формат сообщения:**
```json
{
  "raw": "!AIVDM,1,1,,A,15Mq3f0P00@9fI8`D3Qf@0@<4wS,0*59",
  "decoded": {
    "mmsi": 273256000,
    "lat": 44.61668,
    "lon": 37.58333,
    "speed": 10.2,
    "course": 180.5,
    "heading": 179.0,
    "status": 0,
    "shipname": "HELENA",
    "callsign": "UBLD",
    "shiptype": 70,
    "imo": 1234567,
    "destination": "NOVOROSSIYSK",
    "draught": 8.5,
    "dim_bow": 100,
    "dim_stern": 30,
    "dim_port": 15,
    "dim_starboard": 15
  },
  "source_id": "helena"
}
```

**Keep-alive:** Клиент может отправлять `"ping"` → сервер отвечает `"pong"`.

---

## 6. База данных

### 6.1 PostgreSQL

| Параметр | Значение |
|----------|----------|
| Хост | postgres (внутри Docker) |
| Порт | 5432 |
| База | `aisdatalog` |
| Пользователь | `ais_service` |
| Пароль | `ais_pass_2026` |

### 6.2 Таблица: `messages`

| Колонка | Тип | Описание |
|----------|-----|----------|
| `id` | SERIAL PRIMARY KEY | Уникальный ID |
| `mmsi` | BIGINT (index) | MMSI судна |
| `source_id` | VARCHAR(64) (index) | ID источника |
| `timestamp` | TIMESTAMPTZ | Время получения |
| `raw_nmea` | TEXT | Оригинальная NMEA строка |
| `decoded_json` | TEXT (nullable) | JSON декодированных данных |
| `lat` | FLOAT (nullable) | Широта |
| `lon` | FLOAT (nullable) | Долгота |
| `speed` | FLOAT (nullable) | Скорость (узлы) |
| `course` | FLOAT (nullable) | Курс COG (°) |
| `heading` | FLOAT (nullable) | Курс HDT (°) |
| `nav_status` | VARCHAR(32) (nullable) | Навигационный статус |

**Индексы:** `(mmsi, timestamp)`

### 6.3 Таблица: `vessels`

| Колонка | Тип | Описание |
|----------|-----|----------|
| `mmsi` | BIGINT PRIMARY KEY | MMSI судна |
| `name` | VARCHAR(128) (nullable) | Название |
| `ship_type` | VARCHAR(64) (nullable) | Тип судна (числовой код) |
| `callsign` | VARCHAR(32) (nullable) | Позывной |
| `imo` | BIGINT (nullable) | IMO номер |
| `dim_bow` | INT (nullable) | Габарит от носа до MMSI антенны |
| `dim_stern` | INT (nullable) | Габарит от кормы до MMSI антенны |
| `dim_port` | INT (nullable) | Габарит от левого борта до MMSI антенны |
| `dim_starboard` | INT (nullable) | Габарит от правого борта до MMSI антенны |
| `destination` | VARCHAR(128) (nullable) | Порт назначения |
| `draught` | FLOAT (nullable) | Осадка (м) |
| `nav_status` | VARCHAR(32) (nullable) | Навигационный статус |
| `is_own` | BOOLEAN, default false | Собственное судно (из AIVDO) |
| `updated_at` | TIMESTAMPTZ | Время последнего обновления |

---

## 7. Клиент

### 7.1 GUI Client (PySide6)

Десктопное приложение для Windows/Linux.

**Скачать:** `https://aisdatalog.freedynamicdns.org/downloads/aisdatalog_client.exe`

**Зависимости:**
```
PySide6>=6.6.0
websockets>=12.0
requests>=2.31.0
```

**Функции:**
- Список источников (Ship) — каждый источник отображается с названием собственного судна и координатами
- Выбор источника из списка — переключает поток данных
- Информационная карточка судна: MMSI, название, позывной, тип, IMO, позиция, скорость, курс, heading, статус, назначение, осадка, габариты
- RAW NMEA поток в реальном времени (QPlainTextEdit)
- Локальный TCP сервер на `127.0.0.1:10110` — транслирует RAW NMEA выбранного источника
- Индикатор подключения
- Лог-терминал

**Запуск:**
```bash
python client/main.py
```

### 7.2 CLI Client

**Команды:**

```bash
# Список источников
python client/cli_client.py sources
python client/cli_client.py sources --active

# Список судов
python client/cli_client.py vessels
python client/cli_client.py vessels --active
python client/cli_client.py vessels --source helena
python client/cli_client.py vessels --own

# История сообщений
python client/cli_client.py history 273256000
python client/cli_client.py history 273256000 --limit 10
python client/cli_client.py history 273256000 --after 2026-07-03T12:00:00
python client/cli_client.py history 273256000 --source helena

# Поток в реальном времени
python client/cli_client.py watch
python client/cli_client.py watch --mmsi 273256000
python client/cli_client.py watch --source helena

# Подключение к локальному TCP
python client/cli_client.py tcp
python client/cli_client.py tcp --port 10110
```

### 7.3 Local TCP Server

Сервер слушает `127.0.0.1:10110` и транслирует RAW NMEA строки всем подключившимся TCP клиентам (например, OpenCPN). Фильтрация по выбранному источнику — только NMEA строки выбранного источника передаются в TCP поток.

---

## 8. OpenCPN

OpenCPN — бесплатная навигационная программа для отображения судов на карте.

**Скачать:** `https://aisdatalog.freedynamicdns.org/downloads/opencpn_5.14.0_setup.exe`

**Настройка подключения:**
1. `Tools → Options → Connections`
2. `Add Connection`
3. Параметры:
   - Type: `Network`
   - Protocol: `TCP`
   - Address: `127.0.0.1`
   - DataPort: `10110`
   - Input Filtering: ✅ checked
   - Checksum Check: ✅ checked
4. `OK`

---

## 9. Модель данных Multi-Source

- Каждый Ship публикует в `aisdatalog/raw/<source_id>`
- Сервер подписан на `aisdatalog/raw/#` и извлекает `source_id` из топика
- **AIVDO** сообщение → судно помечается `is_own=True` для этого `source_id`
- **AIVDM** сообщения → другие суда (`is_own=False`)
- Каждый источник имеет ровно одно "собственное" судно (из AIVDO)
- Остальные суда — контекст для этого источника
- Клиент отображает суда только выбранного источника
- TCP forwarder фильтрует NMEA по выбранному источнику

---

## 10. Nginx Конфигурация

Сервер `aisdatalog.freedynamicdns.org`:
- HTTP (80) → redirect to HTTPS (443)
- HTTPS (443):
  - `/ws/` → proxy WebSocket на FastAPI (8000)
  - `/api/` → proxy REST на FastAPI (8000)
  - `/downloads/` → статика из `/usr/share/nginx/html/downloads/` (на хосте `./downloads/`)
  - `/` → proxy на FastAPI (отдаёт стартовую страницу)
- SSL: Let's Encrypt, TLS 1.2/1.3

---

## 11. Безопасность

- SSH: только ключи (парольная аутентификация отключена)
- UFW: порты 22, 80, 443, 8883
- MQTT TLS: порт 8883 с Let's Encrypt сертификатом
- MQTT пароль: `<MQTT_PASSWORD>` (пользователь `m5_cardputer`)
- База данных: доступна только внутри Docker сети
- FastAPI: доступен только через nginx (не проксирован наружу)

---

## 12. Файловая структура проекта

```
aisdatalog/
├── AGENTS.md
├── DOCS.md                          # Этот файл
├── emulate_m5.py                    # Эмулятор AIS данных
├── upload_client.sh                 # Загрузка клиента на сервер
├── server.txt                       # Учётные данные сервера
├── certs/
│   ├── ca.crt
│   ├── client.crt
│   └── client.key
├── data/
│   ├── 001_mode3.log                # 70K строк
│   └── aisdata.txt                  # 2.3M строк
├── server/
│   ├── docker-compose.yml
│   ├── Dockerfile
│   ├── requirements.txt
│   ├── app/
│   │   ├── main.py                  # FastAPI entrypoint
│   │   ├── mqtt_client.py           # MQTT subscriber + AIS decoding
│   │   ├── router.py                # REST + WebSocket endpoints
│   │   ├── database.py              # SQLAlchemy models
│   │   ├── schemas.py               # Pydantic schemas
│   │   └── static/
│   │       └── index.html           # Стартовая страница
│   ├── mosquitto/
│   │   └── mosquitto.conf
│   ├── nginx/
│   │   └── default.conf
│   └── downloads/                   # Файлы для скачивания
│       ├── opencpn_5.14.0_setup.exe
│       └── aisdatalog_client.exe
└── client/
    ├── requirements.txt
    ├── main.py                      # Точка входа GUI
    ├── cli_client.py                # CLI интерфейс
    ├── local_tcp_server.py          # TCP forwarder
    └── ui/
        ├── main_window.py           # Главное окно PySide6
        ├── vessel_list.py           # SourceList widget
        └── connection_indicator.py  # ConnectionIndicator widget
```

---

## 13. Навигационный статус (AIS)

| Код | Статус |
|-----|--------|
| 0 | Under way (engine) |
| 1 | At anchor |
| 2 | Not under command |
| 3 | Restricted manoeuverability |
| 4 | Constrained by draught |
| 5 | Moored |
| 6 | Aground |
| 7 | Engaged in fishing |
| 8 | Under way (sailing) |
| 11 | Towing astern |
| 12 | Pushing ahead / alongside |
| 15 | Not defined |

---

## 14. PyPI зеркало

При установке зависимостей на сервере используется зеркало:
```
https://pypi.tuna.tsinghua.edu.cn/simple
```

---

## 15. Типичные команды

```bash
# Подключение к серверу
ssh -i ~/.ssh/aisdatalog_server root@45.95.202.85

# Перезапуск
docker compose -f /root/server/docker-compose.yml restart fastapi

# Просмотр логов
docker compose -f /root/server/docker-compose.yml logs -f fastapi

# Загрузка файла на сервер
scp -i ~/.ssh/aisdatalog_server -C файл root@45.95.202.85:/root/server/downloads/

# Запуск эмулятора
python emulate_m5.py --source-id my-source --data-file data/aisdata.txt --batch 20 --delay 0.3

# CLI запрос
python client/cli_client.py sources --active
python client/cli_client.py vessels --active
python client/cli_client.py watch --source helena
```
