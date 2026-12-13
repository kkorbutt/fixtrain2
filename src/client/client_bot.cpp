#include <quickfix/Application.h>
#include <quickfix/SessionSettings.h>
#include <quickfix/FileStore.h>
#include <quickfix/FileLog.h>
#include <quickfix/SocketInitiator.h>
#include <quickfix/Session.h>
#include <quickfix/Exceptions.h>
#include <quickfix/fix44/MarketDataRequest.h>
#include <quickfix/fix44/MarketDataSnapshotFullRefresh.h>
#include <quickfix/fix44/NewOrderSingle.h>
#include <quickfix/fix44/OrderCancelRequest.h>
#include <quickfix/fix44/ExecutionReport.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <sys/select.h>
#include <termios.h>
#include <unistd.h>

using namespace std;

// ============================================================
// Настройки скорости работы и обновления экрана.
// Все значения заданы в миллисекундах. При необходимости их можно
// переопределить при сборке, например:
//   cmake -DCMAKE_CXX_FLAGS="-DBOT_RENDER_INTERVAL_MS=100"
// ============================================================

// Скорость обновления экрана: как часто перерисовывается статус бота.
#ifndef BOT_RENDER_INTERVAL_MS
#define BOT_RENDER_INTERVAL_MS 250
#endif

// Скорость работы основного цикла: опрос клавиатуры и проверка
// необходимости перерисовки. Меньше значение — быстрее реакция
// на нажатия q и p.
#ifndef BOT_LOOP_INTERVAL_MS
#define BOT_LOOP_INTERVAL_MS 50
#endif

static_assert(BOT_RENDER_INTERVAL_MS > 0, "BOT_RENDER_INTERVAL_MS must be positive");
static_assert(BOT_LOOP_INTERVAL_MS > 0, "BOT_LOOP_INTERVAL_MS must be positive");

namespace {

volatile std::sig_atomic_t g_stopRequested = 0;

void handleStopSignal(int) {
    g_stopRequested = 1;
}

// ============================================================
// Неблокирующий ввод с клавиатуры (Linux)
// ============================================================
bool kbhit() {
    struct timeval tv = { 0L, 0L };
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(STDIN_FILENO, &fds);
    return select(STDIN_FILENO + 1, &fds, NULL, NULL, &tv) > 0;
}

// Чтение одного символа напрямую из stdin, минуя буфер stdio:
// иначе нажатие может «застрять» в буфере и не сработать.
int getch() {
    unsigned char ch = 0;
    const ssize_t bytesRead = ::read(STDIN_FILENO, &ch, 1);
    if (bytesRead <= 0) {
        return EOF;
    }
    return static_cast<int>(ch);
}

// Терминал переводится в неканонический режим на всё время работы,
// чтобы одиночные нажатия q и p срабатывали без Enter.
class TerminalRawMode {
public:
    TerminalRawMode() : active_(false) {
        if (tcgetattr(STDIN_FILENO, &original_) != 0) {
            return;
        }

        struct termios raw = original_;
        raw.c_lflag &= ~(ICANON | ECHO);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;

        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
            active_ = true;
        }
    }

    ~TerminalRawMode() {
        if (active_) {
            tcsetattr(STDIN_FILENO, TCSANOW, &original_);
        }
    }

private:
    TerminalRawMode(const TerminalRawMode&) = delete;
    TerminalRawMode& operator=(const TerminalRawMode&) = delete;

    struct termios original_;
    bool active_;
};

const char* const CLEAR_SCREEN = "\033[2J\033[H";
const char* const COLOR_RESET  = "\033[0m";
const char* const COLOR_GREEN  = "\033[32m";
const char* const COLOR_RED    = "\033[31m";
const char* const COLOR_YELLOW = "\033[33m";
const char* const COLOR_CYAN   = "\033[36m";
const char* const COLOR_GRAY   = "\033[90m";
const char* const COLOR_BOLD   = "\033[1m";

const double ARBITRAGE_THRESHOLD = 0.0001;
const double ORDER_QUANTITY = 1000000.0;

// Шаг цены CNY/BYN: 1 пункт = 0.0001 BYN. На эту величину наша
// заявка на продажу должна быть лучше лучшего чужого предложения.
const double CNY_BYN_POINT = 0.0001;

// Приведение цены к шагу. Убирает погрешность double, из-за которой
// 0.4553 - 0.0001 может превратиться в 0.4551999999999999.
double roundToPoint(double price) {
    return round(price / CNY_BYN_POINT) * CNY_BYN_POINT;
}

// Сравнение цен с точностью до половины пункта. Цены CNY/BYN кратны
// пункту, поэтому такой допуск надёжно убирает погрешность double.
bool samePrice(double lhs, double rhs) {
    return fabs(lhs - rhs) < CNY_BYN_POINT / 2.0;
}

string formatPrice(double price, int precision) {
    ostringstream out;
    out << fixed << setprecision(precision) << price;
    return out.str();
}

string formatQuantity(double quantity) {
    ostringstream out;
    out << fixed << setprecision(0) << quantity;
    return out.str();
}

// Количество UTF-8 символов (нужно для ровных колонок: setw считает байты).
size_t utf8Length(const string& text) {
    size_t length = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        if ((ch & 0xC0) != 0x80) {
            ++length;
        }
    }
    return length;
}

string padRight(const string& text, size_t width) {
    string result = text;
    const size_t length = utf8Length(text);
    if (length < width) {
        result.append(width - length, ' ');
    }
    return result;
}

string padLeft(const string& text, size_t width) {
    const size_t length = utf8Length(text);
    if (length >= width) {
        return text;
    }
    return string(width - length, ' ') + text;
}

} // namespace

// ============================================================
// Состояние лучших цен по инструменту
// ============================================================
struct MarketState {
    double bestBid = 0.0;
    double bestAsk = 0.0;
    bool   isValid = false;
};

// ============================================================
// Автоматический арбитражный робот
// ============================================================
class ArbitrageBot : public FIX::Application {
public:
    ArbitrageBot() : running_(true), autoTradingEnabled_(true) {}

    bool isRunning() const {
        return running_.load();
    }

    void stop() {
        running_ = false;
    }

    void toggleAutoTrading() {
        autoTradingEnabled_ = !autoTradingEnabled_.load();
    }

    // Единственное место вывода в терминал.
    void displayStatus();

    // ============================================================
    // Колбэки FIX::Application
    // ============================================================
    void onCreate(const FIX::SessionID&) override {}

    void onLogon(const FIX::SessionID& sessionID) override {
        currentSessionID_ = sessionID;

        {
            lock_guard<mutex> lock(stateMutex_);
            resetMarketDataLocked();
            clearActiveOrderLocked();
            resetArbitrageEpisodeLocked();
            lastEvent_.clear();
            lastEventProfit_ = false;
            lastEventError_ = false;
        }

        subscribeToMarketData();
    }

    void onLogout(const FIX::SessionID&) override {
        lock_guard<mutex> lock(stateMutex_);
        resetMarketDataLocked();
        clearActiveOrderLocked();
        resetArbitrageEpisodeLocked();
        lastEvent_ = "Соединение с симулятором потеряно";
        lastEventProfit_ = false;
        lastEventError_ = true;
    }

    void fromApp(const FIX::Message& message, const FIX::SessionID&)
        throw(FIX::FieldNotFound, FIX::IncorrectDataFormat,
              FIX::IncorrectTagValue, FIX::UnsupportedMessageType) override {

        FIX::MsgType msgType;
        message.getHeader().getField(msgType);
        const string type = msgType.getString();

        if (type == "W") {
            parseMarketData(message);
        } else if (type == "8") {
            parseExecutionReport(message);
        } else if (type == "9") {
            parseOrderCancelReject(message);
        } else if (type == "Y" || type == "3" || type == "j") {
            lock_guard<mutex> lock(stateMutex_);
            lastEvent_ = "Запрос отклонён сервером";
            lastEventProfit_ = false;
            lastEventError_ = true;
        } else {
            throw FIX::UnsupportedMessageType();
        }
    }

    void toApp(FIX::Message&, const FIX::SessionID&)
        throw(FIX::DoNotSend) override {}

    void fromAdmin(const FIX::Message&, const FIX::SessionID&)
        throw(FIX::FieldNotFound, FIX::IncorrectDataFormat,
              FIX::IncorrectTagValue, FIX::RejectLogon) override {}

    void toAdmin(FIX::Message&, const FIX::SessionID&) override {}

private:
    // ============================================================
    // Подписка на три инструмента одним MarketDataRequest
    // ============================================================
    void subscribeToMarketData() {
        try {
            FIX44::MarketDataRequest request(
                FIX::MDReqID("ARB_MD_REQ"),
                FIX::SubscriptionRequestType(
                    FIX::SubscriptionRequestType_SNAPSHOT_PLUS_UPDATES),
                FIX::MarketDepth(0));

            FIX44::MarketDataRequest::NoMDEntryTypes bidGroup;
            bidGroup.set(FIX::MDEntryType(FIX::MDEntryType_BID));
            request.addGroup(bidGroup);

            FIX44::MarketDataRequest::NoMDEntryTypes offerGroup;
            offerGroup.set(FIX::MDEntryType(FIX::MDEntryType_OFFER));
            request.addGroup(offerGroup);

            const char* symbols[] = { "CNY/BYN", "RUB/BYN", "CNY/RUB" };
            for (size_t i = 0; i < sizeof(symbols) / sizeof(symbols[0]); ++i) {
                FIX44::MarketDataRequest::NoRelatedSym symbolGroup;
                symbolGroup.set(FIX::Symbol(symbols[i]));
                request.addGroup(symbolGroup);
            }

            FIX::Session::sendToTarget(request, currentSessionID_);
        } catch (...) {
            lock_guard<mutex> lock(stateMutex_);
            lastEvent_ = "Не удалось отправить MarketDataRequest";
            lastEventProfit_ = false;
            lastEventError_ = true;
        }
    }

    // ============================================================
    // Разбор рыночных данных по трём инструментам
    // ============================================================
    void parseMarketData(const FIX::Message& msg) {
        FIX::Symbol symbol;
        msg.getField(symbol);

        if (!msg.isSetField(FIX::FIELD::NoMDEntries)) {
            return;
        }

        FIX::NoMDEntries noEntries;
        msg.getField(noEntries);

        double bid = 0.0;
        double ask = 0.0;

        for (int i = 1; i <= noEntries.getValue(); ++i) {
            FIX44::MarketDataSnapshotFullRefresh::NoMDEntries group;
            msg.getGroup(i, group);

            FIX::MDEntryType entryType;
            FIX::MDEntryPx entryPrice;
            group.getField(entryType);
            group.getField(entryPrice);

            if (entryType == FIX::MDEntryType_BID) {
                if (entryPrice.getValue() > bid) {
                    bid = entryPrice.getValue();
                }
            } else if (entryType == FIX::MDEntryType_OFFER) {
                if (ask == 0.0 || entryPrice.getValue() < ask) {
                    ask = entryPrice.getValue();
                }
            }
        }

        {
            lock_guard<mutex> lock(stateMutex_);
            MarketState* state = stateForSymbol(symbol.getString());
            if (state == NULL) {
                return;
            }

            if (bid > 0.0) {
                state->bestBid = bid;
            }
            if (ask > 0.0) {
                state->bestAsk = ask;
            }
            state->isValid = (state->bestBid > 0.0 && state->bestAsk > 0.0);
        }

        // Арбитраж проверяем только после обновления CNY/BYN: именно по
        // этому инструменту выставляется заявка, поэтому решение должно
        // приниматься по его самому свежему стакану. Иначе одно и то же
        // событие рынка проверялось бы трижды — по одному разу на символ.
        if (symbol.getString() == "CNY/BYN") {
            evaluateArbitrage();
        }
    }

    // ============================================================
    // Разбор исполнения и фиксация прибыли
    // ============================================================
    void parseExecutionReport(const FIX::Message& msg) {
        FIX::ExecType execType;
        msg.getField(execType);

        bool isFill = (execType == FIX::ExecType_FILL) ||
                      (execType == FIX::ExecType_TRADE);
        bool isRejected = (execType == FIX::ExecType_REJECTED);
        bool isCanceled = (execType == FIX::ExecType_CANCELED);

        // OrdStatus — более надёжный признак терминального состояния:
        // некоторые серверы присылают ExecType=NEW вместе с OrdStatus.
        if (msg.isSetField(FIX::FIELD::OrdStatus)) {
            FIX::OrdStatus ordStatus;
            msg.getField(ordStatus);
            if (ordStatus == FIX::OrdStatus_FILLED) {
                isFill = true;
            } else if (ordStatus == FIX::OrdStatus_CANCELED) {
                isCanceled = true;
            } else if (ordStatus == FIX::OrdStatus_REJECTED) {
                isRejected = true;
            }
        }

        // Остаток по заявке. Если он больше нуля, исполнение частичное:
        // заявка продолжает работать и остаётся единственной активной.
        double leavesQty = 0.0;
        bool hasLeavesQty = false;
        if (msg.isSetField(FIX::FIELD::LeavesQty)) {
            FIX::LeavesQty leaves;
            msg.getField(leaves);
            leavesQty = leaves.getValue();
            hasLeavesQty = true;
        }

        string targetClOrdID;
        if (msg.isSetField(FIX::FIELD::OrigClOrdID)) {
            FIX::OrigClOrdID origClOrdID;
            msg.getField(origClOrdID);
            targetClOrdID = origClOrdID.getString();
        } else if (msg.isSetField(FIX::FIELD::ClOrdID)) {
            FIX::ClOrdID clOrdID;
            msg.getField(clOrdID);
            targetClOrdID = clOrdID.getString();
        }

        if (targetClOrdID.empty()) {
            return;
        }

        // Замена выставляется уже после выхода из-под блокировки,
        // чтобы не держать stateMutex_ во время отправки FIX-сообщения.
        string replaceClOrdID;
        double replacePrice = 0.0;
        double replaceQty = 0.0;

        {
            lock_guard<mutex> lock(stateMutex_);
            if (activeClOrdID.empty() || targetClOrdID != activeClOrdID) {
                return;
            }

            if (isFill) {
                // Частичное исполнение: активная заявка не снимается,
                // иначе бот выставит вторую и стакан начнёт заполняться.
                if (hasLeavesQty && leavesQty > 0.0) {
                    activeOrderQty = leavesQty;
                    // Заявка исполнена частично, поэтому перестановка
                    // (если она была запрошена) должна быть отменена:
                    // отменять нужно уже изменившийся остаток.
                    clearRepriceLocked();

                    ostringstream event;
                    event << "[PARTIAL] Заявка исполнена частично, остаток: "
                          << formatQuantity(leavesQty) << " CNY/BYN";
                    lastEvent_ = event.str();
                    lastEventProfit_ = false;
                    lastEventError_ = false;
                    return;
                }

                // Синтетическая покупка зафиксирована в момент входа,
                // а цена продажи берётся из отчёта об исполнении.
                const double syntheticBuyPrice = activeSyntheticAsk;
                double directSellPrice = activeOrderPrice;
                if (msg.isSetField(FIX::FIELD::LastPx)) {
                    FIX::LastPx lastPx;
                    msg.getField(lastPx);
                    directSellPrice = lastPx.getValue();
                }
                const double spread = directSellPrice - syntheticBuyPrice;

                ostringstream event;
                event << fixed << setprecision(4)
                      << "[PROFIT] Купили через синтетику по " << syntheticBuyPrice
                      << ", продали напрямую по " << directSellPrice
                      << ". Спред: " << spread << " BYN за 1 CNY";

                lastEvent_ = event.str();
                lastEventProfit_ = true;
                lastEventError_ = false;
                clearActiveOrderLocked();

                // Заявка исполнена — арбитражная возможность отработана.
                // Флаг эпизода остаётся выставленным, поэтому повторная
                // заявка по тому же сигналу не появится: иначе на каждом
                // тике рынка в стакан добавлялась бы новая заявка.
            } else if (isCanceled) {
                if (repricePending_) {
                    // Отмена — подтверждение перестановки. Новый ордер
                    // выставляем только после подтверждения, иначе в
                    // стакане на короткое время оказались бы две заявки.
                    const double targetPrice = cnByn.isValid
                        ? roundToPoint(cnByn.bestAsk - CNY_BYN_POINT)
                        : 0.0;
                    const double quantity =
                        (activeOrderQty > 0.0) ? activeOrderQty : ORDER_QUANTITY;

                    if (autoTradingEnabled_.load() && targetPrice > 0.0) {
                        // Синтетическая покупка была зафиксирована при
                        // входе и при перестановке не меняется.
                        const double syntheticBuyPrice = activeSyntheticAsk;

                        replaceClOrdID = "ARB_" + to_string(++orderCounter_);
                        replacePrice = targetPrice;
                        replaceQty = quantity;

                        clearActiveOrderLocked();

                        activeClOrdID = replaceClOrdID;
                        activeSide = FIX::Side_SELL;
                        activeOrderPrice = replacePrice;
                        activeOrderQty = replaceQty;
                        activeSyntheticAsk = syntheticBuyPrice;
                        activeDirectAsk = cnByn.bestAsk;
                        arbitrageEpisodeUsed_ = true;

                        ostringstream event;
                        event << fixed << setprecision(4)
                              << "[REPRICE] Заявка переставлена: SELL "
                              << formatQuantity(replaceQty)
                              << " CNY/BYN @ " << replacePrice;
                        lastEvent_ = event.str();
                        lastEventProfit_ = false;
                        lastEventError_ = false;
                    } else {
                        clearActiveOrderLocked();
                        resetArbitrageEpisodeLocked();
                        lastEvent_ = autoTradingEnabled_.load()
                            ? "Перестановка отменена: нет данных стакана"
                            : "Перестановка отменена: автоторговля на паузе";
                        lastEventProfit_ = false;
                        lastEventError_ = true;
                    }
                } else {
                    lastEvent_ = "Арбитражный ордер отменён";
                    lastEventProfit_ = false;
                    lastEventError_ = true;
                    clearActiveOrderLocked();
                    // Рабочей заявки нет — разрешаем повторную попытку.
                    resetArbitrageEpisodeLocked();
                }
            } else if (isRejected) {
                lastEvent_ = "Арбитражный ордер отклонён сервером";
                lastEventProfit_ = false;
                lastEventError_ = true;
                clearActiveOrderLocked();
                // Рабочей заявки нет — разрешаем повторную попытку.
                resetArbitrageEpisodeLocked();
            }
        }

        if (!replaceClOrdID.empty()) {
            sendNewOrder(replaceClOrdID, replacePrice, replaceQty);
        }
    }

    void parseOrderCancelReject(const FIX::Message& msg) {
        if (!msg.isSetField(FIX::FIELD::OrigClOrdID)) {
            return;
        }

        FIX::OrigClOrdID origClOrdID;
        msg.getField(origClOrdID);

        lock_guard<mutex> lock(stateMutex_);
        if (origClOrdID.getString() != activeClOrdID) {
            return;
        }

        lastEvent_ = repricePending_
            ? "Отмена заявки для перестановки отклонена"
            : "Отмена арбитражного ордера отклонена";
        lastEventProfit_ = false;
        lastEventError_ = true;
        clearActiveOrderLocked();
        resetArbitrageEpisodeLocked();
    }

    // ============================================================
    // Поиск арбитража, выставление и сопровождение заявки
    // ============================================================
    void evaluateArbitrage() {
        string newClOrdID;
        double newOrderPrice = 0.0;

        string cancelClOrdID;
        string cancelOrigClOrdID;
        double cancelQty = 0.0;

        {
            lock_guard<mutex> lock(stateMutex_);

            if (!autoTradingEnabled_.load()) {
                return;
            }
            if (!cnByn.isValid) {
                return;
            }

            const double directCnyBynAsk = cnByn.bestAsk;
            const bool syntheticValid = rubByn.isValid && cnyRub.isValid;
            const double syntheticCnyBynAsk = syntheticValid
                ? cnyRub.bestAsk * rubByn.bestAsk
                : 0.0;
            const double arbitrageSpread = syntheticValid
                ? directCnyBynAsk - syntheticCnyBynAsk
                : 0.0;
            const bool arbitrageFound = syntheticValid &&
                (arbitrageSpread > ARBITRAGE_THRESHOLD);

            // Арбитраж исчез — текущий эпизод завершён. Следующая
            // возможность сможет выставить новую заявку.
            if (!arbitrageFound) {
                resetArbitrageEpisodeLocked();
            }

            // Сопровождение уже работающей заявки. Оно не зависит от
            // текущего арбитражного спреда: пока заявка жива, её цена
            // должна оставаться на 1 пункт лучше лучшего чужого ask.
            if (hasActiveSellOrderLocked()) {
                const double targetPrice =
                    roundToPoint(directCnyBynAsk - CNY_BYN_POINT);

                // Переставляем заявку в двух случаях:
                //  1) чужой ask опустился ниже нашей цены — перебиваем
                //     его на 1 пункт;
                //  2) рынок ушёл выше, и разрыв стал больше 1 пункта —
                //     подтягиваем заявку, чтобы разрыв снова был 1 пункт.
                if (targetPrice > 0.0 &&
                    !samePrice(targetPrice, activeOrderPrice)) {
                    if (repricePending_) {
                        // Отмена уже отправлена: уточняем цену новой
                        // заявки по самому свежему стакану.
                        repriceTargetPrice_ = targetPrice;
                    } else {
                        repricePending_ = true;
                        repriceTargetPrice_ = targetPrice;
                        cancelClOrdID_ = "CXL_" + to_string(++cancelCounter_);

                        cancelClOrdID = cancelClOrdID_;
                        cancelOrigClOrdID = activeClOrdID;
                        cancelQty = activeOrderQty;

                        ostringstream event;
                        event << fixed << setprecision(4)
                              << "[REPRICE] Чужой ask: " << directCnyBynAsk
                              << " | Переставляем: " << activeOrderPrice
                              << " -> " << targetPrice;
                        lastEvent_ = event.str();
                        lastEventProfit_ = false;
                        lastEventError_ = false;
                    }
                }
                return;
            }

            if (repricePending_) {
                return;
            }

            if (!arbitrageFound || arbitrageEpisodeUsed_) {
                return;
            }

            // Продаём на 1 пункт лучше лучшего чужого предложения.
            const double orderPrice =
                roundToPoint(directCnyBynAsk - CNY_BYN_POINT);

            // Защита от некорректных данных: цена должна остаться
            // положительной и действительно лучше лучшего ask.
            if (!(orderPrice > 0.0) || !(orderPrice < directCnyBynAsk)) {
                return;
            }

            newClOrdID = "ARB_" + to_string(++orderCounter_);
            newOrderPrice = orderPrice;

            activeClOrdID = newClOrdID;
            activeSide = FIX::Side_SELL;
            activeOrderPrice = orderPrice;
            activeOrderQty = ORDER_QUANTITY;
            activeSyntheticAsk = syntheticCnyBynAsk;
            activeDirectAsk = directCnyBynAsk;
            arbitrageEpisodeUsed_ = true;

            ostringstream event;
            event << fixed << setprecision(5)
                  << "[ARB] Синтетический ask: " << syntheticCnyBynAsk
                  << " | Прямой ask: " << directCnyBynAsk
                  << " | Спред: " << arbitrageSpread
                  << " | SELL CNY/BYN @ " << orderPrice;
            lastEvent_ = event.str();
            lastEventProfit_ = false;
            lastEventError_ = false;
        }

        if (!cancelClOrdID.empty()) {
            sendOrderCancelRequest(cancelClOrdID, cancelOrigClOrdID, cancelQty);
        }
        if (!newClOrdID.empty()) {
            sendNewOrder(newClOrdID, newOrderPrice, ORDER_QUANTITY);
        }
    }

    // ============================================================
    // Отправка новой заявки на продажу CNY/BYN
    // ============================================================
    void sendNewOrder(const string& clOrdID, double price, double quantity) {
        try {
            FIX44::NewOrderSingle order(
                FIX::ClOrdID(clOrdID),
                FIX::Side(FIX::Side_SELL),
                FIX::TransactTime(),
                FIX::OrdType(FIX::OrdType_LIMIT));

            order.set(FIX::Symbol("CNY/BYN"));
            order.set(FIX::OrderQty(quantity));
            order.set(FIX::Price(price));
            order.set(FIX::TimeInForce(FIX::TimeInForce_GOOD_TILL_CANCEL));
            order.set(FIX::HandlInst('1'));

            FIX::Session::sendToTarget(order, currentSessionID_);
        } catch (...) {
            lock_guard<mutex> lock(stateMutex_);
            if (activeClOrdID == clOrdID) {
                clearActiveOrderLocked();
                resetArbitrageEpisodeLocked();
                lastEvent_ = "Не удалось выставить арбитражный ордер";
                lastEventProfit_ = false;
                lastEventError_ = true;
            }
        }
    }

    // ============================================================
    // Отправка запроса отмены для перестановки заявки.
    // Поиск на стороне симулятора идёт по OrigClOrdID.
    // ============================================================
    void sendOrderCancelRequest(const string& cancelClOrdID,
                                const string& origClOrdID,
                                double quantity) {
        try {
            FIX44::OrderCancelRequest request(
                FIX::OrigClOrdID(origClOrdID),
                FIX::ClOrdID(cancelClOrdID),
                FIX::Side(FIX::Side_SELL),
                FIX::TransactTime());

            request.set(FIX::Symbol("CNY/BYN"));
            if (quantity > 0.0) {
                request.set(FIX::OrderQty(quantity));
            }

            FIX::Session::sendToTarget(request, currentSessionID_);
        } catch (...) {
            lock_guard<mutex> lock(stateMutex_);
            if (activeClOrdID == origClOrdID) {
                // Отмена не ушла — заявка остаётся в стакане по старой
                // цене, а следующее обновление рынка повторит попытку.
                clearRepriceLocked();
                lastEvent_ = "Не удалось отправить отмену для перестановки";
                lastEventProfit_ = false;
                lastEventError_ = true;
            }
        }
    }

    MarketState* stateForSymbol(const string& symbol) {
        if (symbol == "CNY/BYN") {
            return &cnByn;
        }
        if (symbol == "RUB/BYN") {
            return &rubByn;
        }
        if (symbol == "CNY/RUB") {
            return &cnyRub;
        }
        return NULL;
    }

    void resetMarketDataLocked() {
        cnByn = MarketState();
        rubByn = MarketState();
        cnyRub = MarketState();
    }

    void clearActiveOrderLocked() {
        activeClOrdID.clear();
        activeOrderPrice = 0.0;
        activeOrderQty = 0.0;
        activeSyntheticAsk = 0.0;
        activeDirectAsk = 0.0;
        clearRepriceLocked();
    }

    // Сброс незавершённой перестановки: отмена уже не нужна либо
    // заявка перестала существовать по другой причине.
    void clearRepriceLocked() {
        repricePending_ = false;
        cancelClOrdID_.clear();
        repriceTargetPrice_ = 0.0;
    }

    // Проверка активной заявки на продажу. Вызывается только под stateMutex_.
    bool hasActiveSellOrderLocked() const {
        return !activeClOrdID.empty() && activeSide == FIX::Side_SELL;
    }

    // Арбитражный эпизод — это непрерывный период, когда условие
    // арбитража выполнено. Внутри эпизода выставляется только одна
    // заявка, поэтому стакан не заполняется лишними заявками.
    void resetArbitrageEpisodeLocked() {
        arbitrageEpisodeUsed_ = false;
    }

    // ============================================================
    // Состояние
    // ============================================================
    MarketState cnByn;
    MarketState rubByn;
    MarketState cnyRub;

    string activeClOrdID;
    FIX::Side activeSide = FIX::Side_SELL;
    double activeOrderPrice = 0.0;
    double activeOrderQty = 0.0;
    double activeSyntheticAsk = 0.0;
    double activeDirectAsk = 0.0;
    bool arbitrageEpisodeUsed_ = false;
    int orderCounter_ = 0;

    // Перестановка заявки: пока отмена не подтверждена, новая заявка
    // не выставляется, иначе в стакане окажутся две живые заявки.
    bool repricePending_ = false;
    string cancelClOrdID_;
    double repriceTargetPrice_ = 0.0;
    int cancelCounter_ = 0;

    string lastEvent_;
    bool lastEventProfit_ = false;
    bool lastEventError_ = false;

    mutable mutex stateMutex_;
    FIX::SessionID currentSessionID_;
    atomic<bool> running_;
    atomic<bool> autoTradingEnabled_;
};

// ============================================================
// Отрисовка интерфейса
// ============================================================
void ArbitrageBot::displayStatus() {
    MarketState cn;
    MarketState rub;
    MarketState cny;

    bool activeOrder = false;
    bool episodeUsed = false;
    bool paused = false;
    string activeID;
    string activeEvent;
    bool eventProfit = false;
    bool eventError = false;
    double activePrice = 0.0;
    double activeQty = 0.0;
    double activeSynthetic = 0.0;
    double activeDirect = 0.0;
    bool repricePending = false;
    double repriceTarget = 0.0;

    {
        lock_guard<mutex> lock(stateMutex_);
        cn = cnByn;
        rub = rubByn;
        cny = cnyRub;

        activeOrder = !activeClOrdID.empty();
        episodeUsed = arbitrageEpisodeUsed_;
        activeID = activeClOrdID;
        activePrice = activeOrderPrice;
        activeQty = activeOrderQty;
        activeSynthetic = activeSyntheticAsk;
        activeDirect = activeDirectAsk;
        repricePending = repricePending_;
        repriceTarget = repriceTargetPrice_;
        paused = !autoTradingEnabled_.load();
        activeEvent = lastEvent_;
        eventProfit = lastEventProfit_;
        eventError = lastEventError_;
    }

    const bool syntheticValid = rub.isValid && cny.isValid;
    const double syntheticCnyBynAsk = syntheticValid
        ? cny.bestAsk * rub.bestAsk
        : 0.0;

    const bool spreadValid = syntheticValid && cn.isValid;
    const double arbitrageSpread = spreadValid
        ? cn.bestAsk - syntheticCnyBynAsk
        : 0.0;

    const bool allValid = cn.isValid && rub.isValid && cny.isValid;
    const bool arbitrageFound = allValid &&
        (arbitrageSpread > ARBITRAGE_THRESHOLD);

    string status;
    const char* statusColor = COLOR_CYAN;

    if (activeOrder) {
        if (paused) {
            status = "Ордер активен (автоторговля на паузе)";
        } else if (repricePending) {
            status = "Переставляем ордер: ждём подтверждения отмены";
        } else {
            status = "Ордер активен, следует за лучшим ask";
        }
        statusColor = COLOR_YELLOW;
    } else if (!allValid) {
        status = "Ожидание данных";
        statusColor = COLOR_GRAY;
    } else if (paused) {
        status = "Пауза";
        statusColor = COLOR_YELLOW;
    } else if (arbitrageFound && episodeUsed) {
        status = "Арбитраж отработан, ожидание нового сигнала";
        statusColor = COLOR_GRAY;
    } else if (arbitrageFound) {
        status = "Поиск арбитража... (условие выполнено)";
        statusColor = COLOR_GREEN;
    } else {
        status = "Поиск арбитража...";
        statusColor = COLOR_CYAN;
    }

    const char* spreadColor = COLOR_RESET;
    if (!spreadValid) {
        spreadColor = COLOR_GRAY;
    } else if (activeOrder) {
        spreadColor = COLOR_YELLOW;
    } else if (arbitrageFound) {
        spreadColor = COLOR_GREEN;
    }

    ostringstream frame;
    frame << COLOR_CYAN << COLOR_BOLD
          << "============================================================\n"
          << "                 FIX ARBITRAGE BOT\n"
          << "============================================================\n"
          << COLOR_RESET;

    frame << padRight(" Инструмент", 24)
          << padLeft("Bid", 12)
          << padLeft("Ask", 14) << '\n';
    frame << "------------------------------------------------------------\n";

    const MarketState* states[] = { &cn, &rub, &cny };
    const char* names[] = { "CNY/BYN", "RUB/BYN", "CNY/RUB (EXT LP)" };
    const int precisions[] = { 4, 5, 4 };

    for (size_t i = 0; i < 3; ++i) {
        const MarketState& state = *states[i];
        frame << padRight(string(" ") + names[i], 24);

        if (!state.isValid) {
            frame << COLOR_GRAY << padLeft("n/a", 12)
                  << padLeft("n/a", 14) << COLOR_RESET << '\n';
        } else {
            frame << padLeft(formatPrice(state.bestBid, precisions[i]), 12)
                  << padLeft(formatPrice(state.bestAsk, precisions[i]), 14) << '\n';
        }
    }

    frame << "------------------------------------------------------------\n";

    frame << padRight(" Синтетический CNY/BYN ask:", 38);
    if (syntheticValid) {
        frame << padLeft(formatPrice(syntheticCnyBynAsk, 5), 12);
    } else {
        frame << COLOR_GRAY << padLeft("n/a", 12) << COLOR_RESET;
    }
    frame << " BYN\n";

    frame << padRight(" Прямой CNY/BYN ask:", 38);
    if (cn.isValid) {
        frame << padLeft(formatPrice(cn.bestAsk, 4), 12);
    } else {
        frame << COLOR_GRAY << padLeft("n/a", 12) << COLOR_RESET;
    }
    frame << " BYN\n";

    frame << padRight(" Арбитражный спред:", 38);
    if (spreadValid) {
        frame << spreadColor << padLeft(formatPrice(arbitrageSpread, 4), 12)
              << COLOR_RESET;
    } else {
        frame << COLOR_GRAY << padLeft("n/a", 12) << COLOR_RESET;
    }
    frame << " BYN\n";

    frame << padRight(" Порог входа:", 38)
          << padLeft(formatPrice(ARBITRAGE_THRESHOLD, 5), 12)
          << " BYN\n";

    frame << "------------------------------------------------------------\n";
    frame << " Статус: " << statusColor << status << COLOR_RESET << '\n';
    frame << " Автоторговля: " << (paused ? COLOR_YELLOW : COLOR_GREEN)
          << (paused ? "ПАУЗА" : "ВКЛЮЧЕНА") << COLOR_RESET << '\n';

    frame << "------------------------------------------------------------\n";
    if (activeOrder) {
        frame << COLOR_YELLOW;
        frame << " АКТИВНЫЙ ОРДЕР\n";
        frame << "   ID: " << activeID << '\n';
        frame << "   SELL " << formatQuantity(activeQty)
              << " CNY/BYN @ " << formatPrice(activePrice, 4) << '\n';
        frame << "   Синтетический вход: "
              << formatPrice(activeSynthetic, 5) << " BYN\n";
        frame << "   Прямой ask при входе: "
              << formatPrice(activeDirect, 5) << " BYN\n";
        frame << "   Сопровождение: 1 пункт лучше лучшего чужого ask\n";
        if (repricePending) {
            frame << "   Перестановка: -> "
                  << formatPrice(repriceTarget, 4)
                  << " (ожидание подтверждения отмены)\n";
        }
        frame << COLOR_RESET;
    } else if (episodeUsed) {
        frame << " Активный ордер: " << COLOR_GRAY
              << "нет (эпизод арбитража отработан)" << COLOR_RESET << '\n';
    } else {
        frame << " Активный ордер: " << COLOR_GRAY << "нет"
              << COLOR_RESET << '\n';
    }

    frame << "------------------------------------------------------------\n";
    frame << " Последнее событие:\n";
    if (activeEvent.empty()) {
        frame << COLOR_GRAY << "   —\n" << COLOR_RESET;
    } else {
        const char* eventColor = eventProfit
            ? COLOR_GREEN
            : (eventError ? COLOR_RED : COLOR_CYAN);
        frame << "   " << eventColor << activeEvent << COLOR_RESET << '\n';
    }

    frame << "------------------------------------------------------------\n";
    frame << " [q] Выход    [p] Пауза/возобновление"
          << "    |    экран: " << BOT_RENDER_INTERVAL_MS << " мс\n";
    frame << COLOR_CYAN << COLOR_BOLD
          << "============================================================\n"
          << COLOR_RESET;

    cout << CLEAR_SCREEN << frame.str() << flush;
}

// ============================================================
// Точка входа
// ============================================================
int main() {
    std::signal(SIGINT, handleStopSignal);
    std::signal(SIGTERM, handleStopSignal);

    try {
        FIX::SessionSettings settings("config/client.cfg");
        ArbitrageBot bot;
        FIX::FileStoreFactory storeFactory("client_data");
        FIX::FileLogFactory logFactory("client_log");
        FIX::SocketInitiator initiator(bot, storeFactory, settings, logFactory);

        initiator.start();

        // Одиночные клавиши (q, p) должны читаться без Enter.
        TerminalRawMode terminalMode;

        chrono::steady_clock::time_point lastRender =
            chrono::steady_clock::now() -
            chrono::milliseconds(BOT_RENDER_INTERVAL_MS);

        while (bot.isRunning() && !g_stopRequested) {
            if (kbhit()) {
                const int ch = getch();

                if (ch == 'q' || ch == 'Q' || ch == EOF) {
                    bot.stop();
                    break;
                }

                if (ch == 'p' || ch == 'P') {
                    bot.toggleAutoTrading();
                    bot.displayStatus();
                    lastRender = chrono::steady_clock::now();
                }
            }

            const chrono::steady_clock::time_point now =
                chrono::steady_clock::now();

            if (now - lastRender >=
                chrono::milliseconds(BOT_RENDER_INTERVAL_MS)) {
                bot.displayStatus();
                lastRender = now;
            }

            this_thread::sleep_for(
                chrono::milliseconds(BOT_LOOP_INTERVAL_MS));
        }

        initiator.stop();
    } catch (...) {
        // Чистый вывод: никаких сообщений об ошибках в терминал.
        return 1;
    }

    return 0;
}
