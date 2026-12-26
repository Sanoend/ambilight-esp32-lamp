# Ambilight-лампа на ESP32 + WS2812B 8×8

**Язык:** [Русский](#русский) · [English](#english)

---

## Русский

Автономная внешняя подсветка: плата ESP32 сама читает цвета Ambilight телевизора Philips по локальной сети и подсвечивает матрицу WS2812B 8×8 (64 светодиода). Компьютер и промежуточный мост не нужны.

### Как это работает

- ESP32 подключается к Wi-Fi 2,4 ГГц и сам опрашивает ТВ:
  `GET https://<TV_HOST>:<TV_PORT>/6/ambilight/processed` (JointSpace API v6, только чтение, root и сопряжение не нужны).
- Из ответа берутся **только верхние зоны** Ambilight (`layer1.top`, у Philips 70PUS8108/60 их 11).
- Из каждого цветового канала вычитается чёрный уровень ТВ (`TV_BLACK_FLOOR`, по умолчанию 11): этот телевизор на чёрном экране отдаёт `(11,11,11)`, а не нули. Всё, что ниже уровня, становится нулём — на чёрном экране лампа гаснет.
- Зоны усредняются поровну, результат сглаживается по времени (коэффициент 0,35) и заполняет все 64 диода одним цветом.
- Если валидных кадров нет дольше 2,5 с, матрица плавно гаснет.
- Частота обновления — около 2 кадров/с: каждый запрос требует нового TLS-рукопожатия (~0,4–0,5 с), так как ТВ отвечает `Connection: close`.

Сертификат ТВ самоподписанный, поэтому проверка TLS отключена (`setInsecure()`). Прошивка не изменяет телевизор и выполняет только GET-запросы.

### Оборудование

- ESP32 DevKit (ESP32-D0WDQ6, 4 МБ flash достаточно).
- Матрица WS2812B 8×8, 64 светодиода.
- Отдельный блок питания 5 В для матрицы; общий GND с ESP32.
- Резистор 330 Ом между GPIO16 и входом данных матрицы (DIN). Для надёжности на длинном проводе можно добавить согласователь уровней 3,3 → 5 В (например, 74AHCT125).

```
ESP32 GPIO16 ──[330 Ω]── DIN матрицы WS2812B 8×8
ESP32 GND ────────────── GND матрицы и БП 5 В
БП 5 В ───────────────── 5V матрицы
```

### Настройка

1. Установите PlatformIO (CLI или расширение VS Code).
2. Скопируйте шаблон конфигурации и заполните локальные значения:

   ```powershell
   Copy-Item src\config.example.h src\config.h
   ```

   В `src/config.h` укажите:
   - `WIFI_SSID` / `WIFI_PASS` — сеть **2,4 ГГц** (ESP32 не видит сети 5 ГГц);
   - `TV_HOST` / `TV_PORT` — IP-адрес телевизора в вашей локальной сети и порт JointSpace (обычно 1926);
   - `TV_BLACK_FLOOR` — чёрный уровень телевизора (для 70PUS8108/60 равен 11; поставьте 0, если ваш ТВ отдаёт на чёрном экране нули).

   `src/config.h` уже добавлен в `.gitignore` — не коммитьте его.

3. Соберите и прошейте плату (порт PlatformIO определит сам или укажите `upload_port`):

   ```powershell
   pio run -t upload
   ```

4. Откройте монитор порта (115200 бод):

   ```powershell
   pio device monitor -b 115200
   ```

   В логах должно появиться `[wifi] connected`, затем `[tv] ok: top zones=... target=(...)...`.

### Команды Serial (115200)

| Команда | Действие |
|---|---|
| `B <0-255>` | Яркость матрицы (сохраняется в NVS платы; по умолчанию 128) |
| `T` | Включить/выключить тестовый паттерн разводки: 8 групп по 8 диодов (R/O/Y/G/C/B/M/W), яркость растёт от 1/8 к 8/8 внутри группы |
| `S` | Вывести статус: Wi-Fi, RSSI, зоны, целевой и показанный цвет, счётчики, яркость |

Веб-интерфейса и UDP-приёмника нет — плата работает самостоятельно.

### Индикация

- Нет Wi-Fi — первый светодиод медленно мигает синим.
- Wi-Fi подключён — короткая тускло-зелёная вспышка.
- Нет кадров от ТВ / ожидание — матрица погашена.

### Примечания

- Проверено на Philips 70PUS8108/60 (JointSpace 6.1.0, 19 зон: 4 слева, 11 сверху, 4 справа; на чёрном экране все зоны `(11,11,11)`).
- На других моделях число верхних зон и чёрный уровень могут отличаться — код усредняет все зоны из `layer1.top`, а уровень задаётся в `config.h`.
- `backup/` и `.pio/` исключены из репозитория; папка `backup/` может содержать локальный исходный тестовый скетч.

### Благодарности

- Исследование и документация JointSpace/Ambilight: [abbguslof/philips-titanos-tools](https://github.com/abbguslof/philips-titanos-tools) — инструментарий для изучения и взлома Philips TV на Titan OS (Novatek NT72690), в том числе `docs/research/08-jointspace-api.md` и `tools/ambilight_controller.py`. Спасибо [@abbguslof](https://github.com/abbguslof) за то, что разобрал и описал эндпоинты Ambilight и выложил их в открытый доступ.

---

## English

A standalone external Ambilight lamp: an ESP32 reads the Philips TV's Ambilight colours directly over the local network and drives a WS2812B 8×8 matrix (64 LEDs). No PC or bridge is required.

### How it works

- The ESP32 joins a 2.4 GHz Wi-Fi network and polls the TV directly:
  `GET https://<TV_HOST>:<TV_PORT>/6/ambilight/processed` (JointSpace API v6, read-only; no root or pairing needed).
- Only the **top Ambilight zones** are used (`layer1.top`; 11 zones on a Philips 70PUS8108/60).
- A per-channel black floor (`TV_BLACK_FLOOR`, default 11) is subtracted, because this TV reports `(11,11,11)` on a black screen instead of zeros. Anything below the floor is clamped to zero, so the lamp turns off on black.
- The top zones are averaged with equal weights, smoothed over time (old-frame weight 0.35), and the resulting colour fills all 64 LEDs.
- If no valid frame arrives for 2.5 s, the matrix fades out.

The TV uses a self-signed certificate, so TLS validation is disabled (`setInsecure()`). The firmware never modifies the TV and only performs GET requests.

Refresh rate is about 2 frames/s: every request needs a fresh TLS handshake (~0.4–0.5 s), because the TV replies with `Connection: close`.

### Hardware

- ESP32 DevKit (ESP32-D0WDQ6, 4 MB flash is enough).
- WS2812B 8×8 matrix, 64 LEDs.
- A separate 5 V power supply for the matrix, with GND common to the ESP32.
- A 330 Ω resistor between GPIO16 and the matrix data input (DIN). For long wires a 3.3 → 5 V level shifter (e.g. 74AHCT125) is recommended.

```
ESP32 GPIO16 ──[330 Ω]── DIN of the WS2812B 8×8 matrix
ESP32 GND ────────────── GND of the matrix and the 5 V PSU
5 V PSU ──────────────── 5V of the matrix
```

### Setup

1. Install PlatformIO (CLI or VS Code extension).
2. Copy the configuration template and fill in your local values:

   ```powershell
   Copy-Item src\config.example.h src\config.h
   ```

   In `src/config.h` set:
   - `WIFI_SSID` / `WIFI_PASS` — a **2.4 GHz** network (the ESP32 cannot see 5 GHz networks);
   - `TV_HOST` / `TV_PORT` — the TV's IP address on your LAN and JointSpace port (usually 1926);
   - `TV_BLACK_FLOOR` — the TV's black level (11 for the 70PUS8108/60; set 0 if your TV reports zeros on a black screen).

   `src/config.h` is already listed in `.gitignore` — never commit it.

3. Build and flash the board (PlatformIO auto-detects the port, or set `upload_port`):

   ```powershell
   pio run -t upload
   ```

4. Open the serial monitor (115200 baud):

   ```powershell
   pio device monitor -b 115200
   ```

   The log should show `[wifi] connected`, then `[tv] ok: top zones=... target=(...)...`.

### Serial commands (115200)

| Command | Action |
|---|---|
| `B <0-255>` | Matrix brightness (stored in NVS; default 128) |
| `T` | Toggle a wiring test pattern: 8 groups of 8 LEDs (R/O/Y/G/C/B/M/W), brightness ramps 1/8 → 8/8 within each group |
| `S` | Print status: Wi-Fi, RSSI, zones, target and shown colour, counters, brightness |

There is no web UI or UDP receiver — the board runs on its own.

### Status LED

- No Wi-Fi — the first LED blinks dim blue slowly.
- Wi-Fi connected — a short dim green flash.
- No frames from the TV / idle — the matrix is off.

### Notes

- Tested on a Philips 70PUS8108/60 (JointSpace 6.1.0, 19 zones: 4 left, 11 top, 4 right; all zones report `(11,11,11)` on a black screen).
- Other models may have a different number of top zones and a different black level — the code averages every zone in `layer1.top`, and the floor is configured in `config.h`.
- `backup/` and `.pio/` are excluded from the repository; `backup/` may hold a local copy of the original test sketch.

### Acknowledgements

- JointSpace/Ambilight research and documentation: [abbguslof/philips-titanos-tools](https://github.com/abbguslof/philips-titanos-tools) — a jailbreak, root and reverse-engineering toolkit for Philips TVs running Titan OS (Novatek NT72690), including `docs/research/08-jointspace-api.md` and `tools/ambilight_controller.py`. Thank you [@abbguslof](https://github.com/abbguslof) for documenting the Ambilight endpoints and sharing the research publicly.
