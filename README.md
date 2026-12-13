# FIX Trading System

trading bot FIX 4.4 QuickFIX. Pasha lubit arbitrage

## components

- **Simulator** — sim exchange (FIX Acceptor)
- **Client Bot** — trading client (FIX Initiator)

## requirements

- Ubuntu/Debian Linux
- g++ 7+
- CMake 3.10+
- libquickfix-dev
- ollama
- ntpro FIX
- git
- svobodniy duh

## installing dependencies

```bash
sudo apt update
sudo apt install -y build-essential libquickfix-dev cmake git
```

## настройка скорости

Скорость работы и частота обновления экрана задаются define-константами
в начале исходников. Все значения — в миллисекундах.

| Define | По умолчанию | Файл | Назначение |
|---|---|---|---|
| `SIM_MARKET_TICK_MS` | 2000 | simulator.cpp | пересчёт стаканов и рассылка FIX-снимков |
| `SIM_LP_TICK_MS` | 2000 | simulator.cpp | обновление котировки внешнего LP (CNY/RUB) |
| `SIM_RENDER_INTERVAL_MS` | 500 | simulator.cpp | перерисовка экрана симулятора |
| `SIM_ORDER_EXEC_DELAY_MS` | 100 | simulator.cpp | пауза перед проверкой исполнения заявки |
| `SIM_ORDER_RETENTION_MS` | 15000 | simulator.cpp | сколько показывать исполненную заявку |
| `SIM_KEY_POLL_MS` | 50 | simulator.cpp | опрос клавиатуры |
| `SIM_SLEEP_SLICE_MS` | 50 | simulator.cpp | шаг прерываемого сна |
| `BOT_RENDER_INTERVAL_MS` | 250 | client_bot.cpp | перерисовка экрана бота |
| `BOT_LOOP_INTERVAL_MS` | 50 | client_bot.cpp | основной цикл и опрос клавиатуры |

Лимитная заявка исполняется только тогда, когда встречная цена пересекает
её лимит. Заявка, цена которой не пересекает рынок, остаётся в стакане
и ждёт изменения лучшей встречной цены.

Значения можно переопределить при сборке, не меняя исходники:

```bash
cmake -S . -B build \
  -DCMAKE_CXX_FLAGS="-DSIM_MARKET_TICK_MS=500 -DSIM_RENDER_INTERVAL_MS=100 -DBOT_RENDER_INTERVAL_MS=100"
cmake --build build
```
