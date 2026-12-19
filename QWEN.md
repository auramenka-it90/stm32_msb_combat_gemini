# QWEN.md — MSB Combat (Qwen)

Прошивка платы **МСБ** (плата коммутации режимов) на **STM32F411RE**. Посредник между
баллистическим компьютером (БК/ВС) и платой ввода-вывода: опрос 31 дискретного входа
и выдача 8 дискретных выходов через ПЛИС Xilinx Spartan-6, обмен с БК по RS-485/RS-422,
отладочный терминал eAssist/DSPA.

Проект CubeIDE называется `msb_combat_qwen_gemini` (не `msb_combat` — это имя соседнего
репозитория `..\C\`, история git у них **не связана**: `git merge`/`cherry-pick` между ними
невозможен, перенос только копированием файлов или `format-patch` + `am`).

Подробное описание алгоритма и режимов сборки — в `README.md`, оно авторитетно.

## Сборка

Собирается **только через STM32CubeIDE** (managed build, `Gnu Make Builder`).
Makefile в репозитории нет, `Debug/` и `Release/` создаются IDE и в git не входят.
Инструмент: MCU ARM GCC, `arm-none-eabi-`, макросы `USE_HAL_DRIVER`, `STM32F411xE`.

| Конфигурация | Линкер-скрипт | Режим |
|---|---|---|
| `Debug` | `STM32F411RETX_FLASH_BL.ld` | под загрузчиком, `0x08020000`, 256K |
| `Release` | `STM32F411RETX_FLASH.ld` | без загрузчика, `0x08000000`, 512K |

Post-build step (в обеих конфигурациях):

```
arm-none-eabi-objcopy -O binary ${BuildArtifactFileName} ${BuildArtifactFileBaseName}.bin
  && ${ProjDirPath}/patch_crc.bat ${BuildArtifactFileBaseName}.bin
  || echo [patch skipped: standalone build, no fw_header in image]
```

`patch_crc.bat` → `patch_crc.py`: ищет сигнатуру `55AA55AA`, дополняет образ `0xFF` до
кратности 4, считает CRC32 (полином `0x04C11DB7`, старший бит первым, init `0xFFFFFFFF`)
по данным после 16-байтного заголовка и прописывает `fw_size` + `crc32` в заголовок.
В standalone-сборке сигнатуры в образе нет — скрипт штатно завершается через `|| echo`.

Проверка на хосте отсутствует. Контроль — на стенде: счётчики `host_stats.rx_crc_err`,
`rx_xor_err`, `rx_drop` не должны расти.

## Три вещи, которые обязаны быть согласованы

Нарушение любой из этих связок даёт небутающуюся или непрошиваемую плату:

1. `APPLICATION_USE_BOOTLOADER` в `board_support_package/board_support_package.h`
   (сейчас `1`) ↔ линкер-скрипт конфигурации ↔ адрес в `SCB->VTOR`.
   При `1`: `STM32F411RETX_FLASH_BL.ld` и `SCB->VTOR = 0x08020000U` в `main()`,
   плюс «паспорт прошивки» `fw_header` в секции `.fw_header`
   (`magic 0x55AA55AA`, `version 1`, `fw_size`/`crc32` = `0xFFFFFFFF`-заполнители).
   При `0`: `STM32F411RETX_FLASH.ld`, паспорта нет, VTOR не трогается.
2. Прошивка ПЛИС ↔ скорость SPI. SCK **6,25 МГц** (prescaler /16) — потолок.
   На 12,5 МГц бюджет MISO не сходится: синхронизатор ПЛИС ~30 нс + мультиплексор ~5 нс
   + удержание STM32 5 нс ≈ 41,5 нс против 40 нс полупериода. 6,25 МГц = 80 нс, запас вдвое.
   Требует прошивку ПЛИС с синхронизаторами (`fpga_msb_combat_gemini`).
3. Приоритет тик-таймера HAL (TIM10) = **1**, «безопасный уровень» FreeRTOS = **5**.
   ISR тика вызывает только `HAL_IncTick()` без OS-API, поэтому ниже 5 стоять законно.
   Остальная периферия — приоритет 5; линия `INTERRUPT_FPGA` в прошивке не используется
   (архитектура опросная), SPI без DMA и прерываний.

## Карта Flash (STM32F411RE, 512K)

| Область | Адрес | Секторы |
|---|---|---|
| Загрузчик | `0x08000000 … 0x0801FFFF` | 0–4 |
| Приложение | `0x08020000 … 0x0805FFFF` (256K) | 5–6 |
| Конфигурация | `0x08060000`, используется 1024 байта | 7 |

⚠️ В `board_support_package/memory/configuration/configuration.h` комментарии в шапке
файла и над секцией говорят «Sector 4: 0x08010000», а реальные `#define` —
`CFG_ADDRESS 0x08060000U` / `CFG_SECTOR FLASH_SECTOR_7`. **Комментарии устарели,
верны дефайны.** Не «исправлять» адреса, опираясь на комментарий.

## Архитектура и где что править

`Core/` — генерация CubeMX/CubeIDE (`main.c`, `freertos.c`, `usart.c`, `spi.c`, `gpio.c`,
`dma.c`, `crc.c`, `adc.c`). Ручные правки — только внутри блоков `USER CODE BEGIN/END`,
иначе перегенерация из `msb_combat_qwen_gemini.ioc` их затрёт.

Вся прикладная логика — в `board_support_package/`:

| Каталог | Назначение |
|---|---|
| `board_support_package.c/.h` | POST `init_hardware()`, битовые маски диагностики `_B_FAULT_*`, `Read_Temperature()`, `delay_us()` (DWT), переключатель `APPLICATION_USE_BOOTLOADER` |
| `fire_control_system/fcs.c/.h` | основной цикл. `fcs_task` — период 20 мс (`FCS_TICK_MS`, 50 Гц). `fcs_get_sensors()` / `fcs_set_sensors()`, `fcs_init_fpga_hardware()`, `fcs_apply_terminal_override()` |
| `fpga/fpga_control.c`, `fpga_reg_map.h` | карта регистров ПЛИС. 10-битный адрес: `[9:6]` Device ID, `[5:0]` offset, макрос `FPGA_S_ADDR(dev, reg)`. Модули: 1 = DEBUG (константа `0xDEAD`), 2 = FCS (константа `0x55AA`), 3 = INTERRUPT CONTROLLER |
| `fpga/stm32_2_fpga_spi_bridge/` | драйвер SPI-моста, 3 устройства, CS = PB0 (`pin_fpga_cs`), SPI Mode 00 |
| `host/host.c/.h` | протокол МСБ↔БК, USART2 **921600 8E1**, DMA **circular** + кольцевой курсор с дельтой и учётом wrap |
| `terminal/` | eAssist/DSPA: `dspa/` (dispatcher, command, signals, telemetry, system, program), `terminal_signals/`, `version_control/`, `wrapper` |
| `memory/configuration/` | `t_dev_cfg dev_cfg` во внутреннем Flash, `get_dev_cfg()` / `save_setting()`, валидность по `CFG_HEADER 0x060865` |
| `pin_management/` | дескрипторы выводов, `gpio_fallbacks.h` |
| `std_com/` | транспорт UART + DMA |
| `usefull_define.h` | `ON`/`OFF`, битовые маски `B0…B31`, угловые макросы (`_ANGLE_*`, `DEG_TO_RAD`, `NORMALIZE_PI`), union `t_float_uint` |

### Протокол МСБ↔БК (`host.h`)

Пакет 32 байта: `start` (1) + `data` (28) + `crc_l`/`crc_h` (2, CRC16-CCITT little-endian,
полином `0x1021`, init `0xFFFF`) + `xor_all` (1). Старт MSB→БК = `0xAA`, БК→MSB = `0x55`.
Структуры wire-формата — `__attribute__((packed))`, флаги через union
`{ uint8_t raw; struct packed { ... } bits; }`. Буферы `HOST_RX_BUF_SIZE` / `HOST_TX_BUF_SIZE` = 128.

Приём байтов от БК пробуждает задачу немедленно; приказы пишутся в `FCS_CONTROL` сразу
(`host_process_rx_pending`). В периодической части: чтение `STATUS_1`/`STATUS_2`, отправка
пакета (`host_send_msb_packet`), перезапись `FCS_CONTROL` (сброс сторожа выходов),
контроль вооружения DMA (`host_rx_guard`).

### Конфигурация устройства

`uart_mux` (`false` = DD19/канал 1, `true` = DD20/канал 2), `latch_period_ms` (по умолчанию 10
= 100 Гц sample-and-hold), маски инверсии входов `fcs_inv_1` (входы 11…26) и `fcs_inv_2` (27…30).

`FPGA_FCS_WD_STARTUP_MS` в `board_support_package.h` сейчас **0** — сторож выходов ПЛИС
**отключён** (режим отладки на стенде). Для боевого применения выставить nonzero (1…65535 мс).

## Соглашения по коду

- **Все комментарии — ASCII English.** Это заявлено в шапке каждого файла; кириллица и
  не-ASCII в исходниках недопустимы (в именах файлов корня — допустимы, они уже есть).
- Шапка файла в стиле Doxygen: `@file` / `@brief` (+ `@attention` в сгенерированных).
- Отступы — табуляция; объявления в блоках выровнены по колонкам.
- Функции — `snake_case` с префиксом модуля: `fcs_`, `host_`, `fpga_`, `dspa_`, `bsp_`.
  Типы — `CamelCase_t`. Макросы и константы — `UPPER_SNAKE`, суффикс `U`.
- Секции в заголовках разделяются баннером `/* === ... === */` с заголовком капсом.
- Логика — `ON`/`OFF` из `usefull_define.h` вместо `true`/`false` там, где это читается как состояние.
- Протокольные структуры всегда `packed`; на выравнивание не полагаться.
- В ISR — никакого FreeRTOS API, кроме `...FromISR`, и только на приоритетах ≥ 5 (численно).

## Чего не делать

- Не править `Drivers/` (HAL/CMSIS) и `Middlewares/` (FreeRTOS) — это вендорский код.
- Не поднимать SPI1 выше 6,25 МГц (см. связку №2 выше).
- Не менять `CFG_ADDRESS`/`CFG_SECTOR` без согласования с загрузчиком — сектор 7 общий.
- Не переключать `APPLICATION_USE_BOOTLOADER`, не поменяв одновременно линкер-скрипт
  в свойствах конфигурации CubeIDE.
- Не коммитить `Debug/` и `Release/`.

## Смежные репозитории

- ПЛИС этой платы: `github.com/auramenka-it90/fpga_msb_combat`
- Загрузчик: `github.com/auramenka-it90/stm32_msb_bootloader`
- Баллистический компьютер: `github.com/auramenka-it90/stm32_bc_combat`,
  `github.com/auramenka-it90/stm32_bc_bootloader`

Документ по защите прошивки: `Архитектура защищенного Bootloader & OTA для STM32.md`,
`Защита прошивки STM32_ Bootloader и OTA.pdf`.
