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
#include <exception>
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

#ifndef BOT_RENDER_INTERVAL_MS
#define BOT_RENDER_INTERVAL_MS 250
#endif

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

bool kbhit() {
    struct timeval tv = { 0L, 0L };
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(STDIN_FILENO, &fds);
    return select(STDIN_FILENO + 1, &fds, NULL, NULL, &tv) > 0;
}

int getch() {
    unsigned char ch = 0;
    const ssize_t bytesRead = ::read(STDIN_FILENO, &ch, 1);
    if (bytesRead <= 0) {
        return EOF;
    }
    return static_cast<int>(ch);
}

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
const double CNY_BYN_POINT = 0.0001;

// Сколько ждём подтверждения отмены, прежде чем отправить запрос заново.
#ifndef BOT_REPRICE_TIMEOUT_MS
#define BOT_REPRICE_TIMEOUT_MS 1000
#endif

const int REPRICE_TIMEOUT_MS = BOT_REPRICE_TIMEOUT_MS;

double roundToPoint(double price) {
    return round(price / CNY_BYN_POINT) * CNY_BYN_POINT;
}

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

struct MarketState {
    double bestBid = 0.0;
    double bestAsk = 0.0;
    bool   isValid = false;
};

class ArbitrageBot : public FIX::Application {
public:
    ArbitrageBot() : running_(true), autoTradingEnabled_(true) {}

    bool isRunning() const { return running_.load(); }
    void stop() { running_ = false; }
    void toggleAutoTrading() { autoTradingEnabled_ = !autoTradingEnabled_.load(); }

    void displayStatus();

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

        // === АГРЕССИВНОЕ ЛОГИРОВАНИЕ ===
        // Рыночные данные (W) идут потоком и уже видны в интерфейсе,
        // поэтому логируем только события, относящиеся к заявкам.
        if (type != "W") {
            std::cerr << "[CLIENT] Получено сообщение MsgType=" << type << std::endl;
        }

        if (type == "W") {
            parseMarketData(message);
        } else if (type == "8") {
            parseExecutionReport(message);
        } else if (type == "9") {
            parseOrderCancelReject(message);
        } else if (type == "Y" || type == "3" || type == "j") {
            string rejectText;
            if (message.isSetField(FIX::FIELD::Text)) {
                FIX::Text text;
                message.getField(text);
                rejectText = text.getString();
            }
            std::cerr << "[CLIENT] Сервер отклонил запрос (MsgType=" << type
                      << "). Text=" << rejectText << std::endl;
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
    void subscribeToMarketData() {
        try {
            FIX44::MarketDataRequest request(
                FIX::MDReqID("ARB_MD_REQ"),
                FIX::SubscriptionRequestType(FIX::SubscriptionRequestType_SNAPSHOT_PLUS_UPDATES),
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
            if (state == NULL) return;

            if (bid > 0.0) state->bestBid = bid;
            if (ask > 0.0) state->bestAsk = ask;
            state->isValid = (state->bestBid > 0.0 && state->bestAsk > 0.0);
        }

        if (symbol.getString() == "CNY/BYN") {
            evaluateArbitrage();
        }
    }

    void parseExecutionReport(const FIX::Message& msg) {
        FIX::ExecType execType;
        msg.getField(execType);

        // === Читаем ключевые теги до любых проверок ===
        string msgClOrdID;
        string msgOrigClOrdID;
        string msgOrdStatus = "<нет>";

        if (msg.isSetField(FIX::FIELD::ClOrdID)) {
            FIX::ClOrdID clOrdID;
            msg.getField(clOrdID);
            msgClOrdID = clOrdID.getString();
        }
        if (msg.isSetField(FIX::FIELD::OrigClOrdID)) {
            FIX::OrigClOrdID origClOrdID;
            msg.getField(origClOrdID);
            msgOrigClOrdID = origClOrdID.getString();
        }
        if (msg.isSetField(FIX::FIELD::OrdStatus)) {
            FIX::OrdStatus ordStatus;
            msg.getField(ordStatus);
            msgOrdStatus = ordStatus.getString();
        }

        // === АГРЕССИВНОЕ ЛОГИРОВАНИЕ: любой ExecutionReport ===
        std::cerr << "[CLIENT] Получен ExecutionReport:"
                  << " ClOrdID(11)=" << msgClOrdID
                  << " OrigClOrdID(41)=" << msgOrigClOrdID
                  << " ExecType(150)=" << execType.getString()
                  << " OrdStatus(39)=" << msgOrdStatus << std::endl;

        bool isFill = (execType == FIX::ExecType_FILL) || (execType == FIX::ExecType_TRADE);
        bool isRejected = (execType == FIX::ExecType_REJECTED);
        bool isCanceled = (execType == FIX::ExecType_CANCELED);

        if (msg.isSetField(FIX::FIELD::OrdStatus)) {
            FIX::OrdStatus ordStatus;
            msg.getField(ordStatus);
            if (ordStatus == FIX::OrdStatus_FILLED) isFill = true;
            else if (ordStatus == FIX::OrdStatus_CANCELED) isCanceled = true;
            else if (ordStatus == FIX::OrdStatus_REJECTED) isRejected = true;
        }

        double leavesQty = 0.0;
        bool hasLeavesQty = false;
        if (msg.isSetField(FIX::FIELD::LeavesQty)) {
            FIX::LeavesQty leaves;
            msg.getField(leaves);
            leavesQty = leaves.getValue();
            hasLeavesQty = true;
        }

        string replaceClOrdID;
        double replacePrice = 0.0;
        double replaceQty = 0.0;

        {
            lock_guard<mutex> lock(stateMutex_);

            // === ИСПРАВЛЕНИЕ: надёжное сопоставление ордеров ===
            // Ответ на отмену приходит с ClOrdID = ID запроса на отмену,
            // а OrigClOrdID = ID исходного ордера. Поэтому проверяем оба тега.
            const bool isOurOrder = !activeClOrdID.empty() &&
                                    (msgClOrdID == activeClOrdID ||
                                     msgOrigClOrdID == activeClOrdID);

            if (!isOurOrder) {
                std::cerr << "[CLIENT] ExecutionReport не относится к активному ордеру"
                          << " (activeClOrdID='"
                          << (activeClOrdID.empty() ? "<пусто>" : activeClOrdID)
                          << "')" << std::endl;
                return;
            }

            if (isFill) {
                if (hasLeavesQty && leavesQty > 0.0) {
                    activeOrderQty = leavesQty;
                    clearRepriceLocked();
                    lastEvent_ = "[PARTIAL] Заявка исполнена частично, остаток: " + formatQuantity(leavesQty) + " CNY/BYN";
                    lastEventProfit_ = false;
                    lastEventError_ = false;
                    return;
                }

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
            } else if (isCanceled) {
                // === ИСПРАВЛЕНИЕ: отмена ОБЯЗАНА снимать блокировку перестановки ===
                const bool wasRepricePending = repricePending_;
                const double quantity = (activeOrderQty > 0.0) ? activeOrderQty : ORDER_QUANTITY;
                const double syntheticBuyPrice = activeSyntheticAsk;
                const double targetPrice = cnByn.isValid
                    ? roundToPoint(cnByn.bestAsk - CNY_BYN_POINT)
                    : 0.0;

                // Сбрасывает activeClOrdID и repricePending_ (через clearRepriceLocked)
                clearActiveOrderLocked();

                std::cerr << "[CLIENT] Отмена подтверждена (ExecType=4):"
                          << " OrigClOrdID=" << msgOrigClOrdID
                          << " ClOrdID=" << msgClOrdID
                          << " repricePending был=" << (wasRepricePending ? "true" : "false")
                          << ", сейчас false" << std::endl;

                if (wasRepricePending &&
                    autoTradingEnabled_.load() &&
                    targetPrice > 0.0) {
                    // Переставляем ордер на актуальную цену.
                    replaceClOrdID = "ARB_" + to_string(++orderCounter_);
                    replacePrice = targetPrice;
                    replaceQty = quantity;

                    activeClOrdID = replaceClOrdID;
                    activeSide = FIX::Side_SELL;
                    activeOrderPrice = replacePrice;
                    activeOrderQty = replaceQty;
                    activeSyntheticAsk = syntheticBuyPrice;
                    activeDirectAsk = cnByn.bestAsk;
                    arbitrageEpisodeUsed_ = true;

                    ostringstream event;
                    event << fixed << setprecision(4)
                          << "[REPRICE_OK] Отмена подтверждена. Выставляем SELL "
                          << formatQuantity(replaceQty) << " CNY/BYN @ " << replacePrice;
                    lastEvent_ = event.str();
                    lastEventProfit_ = false;
                    lastEventError_ = false;
                } else if (wasRepricePending) {
                    resetArbitrageEpisodeLocked();
                    lastEvent_ = autoTradingEnabled_.load()
                        ? "Перестановка отменена: нет данных стакана"
                        : "Перестановка отменена: автоторговля на паузе";
                    lastEventProfit_ = false;
                    lastEventError_ = true;
                } else {
                    resetArbitrageEpisodeLocked();
                    lastEvent_ = "Арбитражный ордер отменён";
                    lastEventProfit_ = false;
                    lastEventError_ = true;
                }
            } else if (isRejected) {
                std::cerr << "[CLIENT] Ордер отклонён сервером: ClOrdID="
                          << msgClOrdID << std::endl;
                lastEvent_ = "Арбитражный ордер отклонён сервером";
                lastEventProfit_ = false;
                lastEventError_ = true;
                clearActiveOrderLocked();
                resetArbitrageEpisodeLocked();
            }
        }

        if (!replaceClOrdID.empty()) {
            sendNewOrder(replaceClOrdID, replacePrice, replaceQty);
        }
    }

    void parseOrderCancelReject(const FIX::Message& msg) {
        string clOrdIDText;
        string origClOrdIDText;
        string rejectText;

        if (msg.isSetField(FIX::FIELD::ClOrdID)) {
            FIX::ClOrdID value;
            msg.getField(value);
            clOrdIDText = value.getString();
        }
        if (msg.isSetField(FIX::FIELD::OrigClOrdID)) {
            FIX::OrigClOrdID value;
            msg.getField(value);
            origClOrdIDText = value.getString();
        }
        if (msg.isSetField(FIX::FIELD::Text)) {
            FIX::Text value;
            msg.getField(value);
            rejectText = value.getString();
        }

        std::cerr << "[CLIENT] Получен OrderCancelReject:"
                  << " ClOrdID(11)=" << clOrdIDText
                  << " OrigClOrdID(41)=" << origClOrdIDText
                  << " Text=" << rejectText << std::endl;

        lock_guard<mutex> lock(stateMutex_);

        const bool matchesActiveOrder =
            !activeClOrdID.empty() &&
            (origClOrdIDText == activeClOrdID || clOrdIDText == activeClOrdID);
        const bool matchesPendingCancel =
            repricePending_ && !cancelClOrdID_.empty() &&
            (clOrdIDText == cancelClOrdID_ || origClOrdIDText == cancelClOrdID_);

        if (!matchesActiveOrder && !matchesPendingCancel) {
            std::cerr << "[CLIENT] OrderCancelReject не относится к активному ордеру"
                      << " (activeClOrdID='"
                      << (activeClOrdID.empty() ? "<пусто>" : activeClOrdID)
                      << "')" << std::endl;
            return;
        }

        std::cerr << "[CLIENT] Отмена отклонена биржей, сбрасываем активный ордер"
                  << " и флаг перестановки" << std::endl;

        lastEvent_ = repricePending_ ? "Отмена заявки для перестановки отклонена" : "Отмена арбитражного ордера отклонена";
        lastEventProfit_ = false;
        lastEventError_ = true;
        clearActiveOrderLocked();
        resetArbitrageEpisodeLocked();
    }

    void evaluateArbitrage() {
        string newClOrdID;
        double newOrderPrice = 0.0;

        string cancelClOrdID;
        string cancelOrigClOrdID;
        double cancelQty = 0.0;

        {
            lock_guard<mutex> lock(stateMutex_);

            if (!autoTradingEnabled_.load() || !cnByn.isValid) return;

            const double directCnyBynAsk = cnByn.bestAsk;
            const bool syntheticValid = rubByn.isValid && cnyRub.isValid;
            const double syntheticCnyBynAsk = syntheticValid ? cnyRub.bestAsk * rubByn.bestAsk : 0.0;
            const double arbitrageSpread = syntheticValid ? directCnyBynAsk - syntheticCnyBynAsk : 0.0;
            const bool arbitrageFound = syntheticValid && (arbitrageSpread > ARBITRAGE_THRESHOLD);

            if (!arbitrageFound) {
                resetArbitrageEpisodeLocked();
            }

            if (hasActiveSellOrderLocked()) {
                const double targetPrice = roundToPoint(directCnyBynAsk - CNY_BYN_POINT);

                // === ИСПРАВЛЕНИЕ: таймаут-защита от зависания ===
                // Проверяется всегда, пока взведён repricePending_, даже если
                // цена уже вернулась к текущей: иначе флаг мог бы зависнуть.
                if (repricePending_) {
                    const chrono::steady_clock::time_point now = chrono::steady_clock::now();
                    const chrono::milliseconds elapsed =
                        chrono::duration_cast<chrono::milliseconds>(now - repriceSentTime_);

                    if (elapsed <= chrono::milliseconds(REPRICE_TIMEOUT_MS)) {
                        // Ещё ждём подтверждения — только обновляем цель.
                        repriceTargetPrice_ = targetPrice;
                        return;
                    }

                    std::cerr << "[CLIENT] ТАЙМАУТ отмены: за " << REPRICE_TIMEOUT_MS
                              << " мс не получен ExecutionReport/OrderCancelReject для"
                              << " OrigClOrdID=" << activeClOrdID
                              << " ClOrdID=" << cancelClOrdID_
                              << " (прошло " << elapsed.count() << " мс)."
                              << " Повторная попытка." << std::endl;

                    // Разрываем цикл ожидания: сбрасываем repricePending_,
                    // чтобы ниже отправить OrderCancelRequest заново.
                    clearRepriceLocked();

                    lastEvent_ = "[CLIENT] ТАЙМАУТ отмены: повторная попытка";
                    lastEventProfit_ = false;
                    lastEventError_ = true;
                }

                if (!(targetPrice > 0.0) || samePrice(targetPrice, activeOrderPrice)) {
                    return;
                }

                repricePending_ = true;
                repriceTargetPrice_ = targetPrice;
                repriceSentTime_ = chrono::steady_clock::now();
                cancelClOrdID_ = "CXL_" + to_string(++cancelCounter_);

                cancelClOrdID = cancelClOrdID_;
                cancelOrigClOrdID = activeClOrdID;
                cancelQty = activeOrderQty;

                ostringstream event;
                event << fixed << setprecision(4)
                      << "[SEND_CXL] Чужой ask: " << directCnyBynAsk
                      << " | Отправляем отмену: " << activeOrderPrice
                      << " -> цель " << targetPrice;
                lastEvent_ = event.str();
                lastEventProfit_ = false;
                lastEventError_ = false;
            } else {
                if (repricePending_) return;

                if (!arbitrageFound || arbitrageEpisodeUsed_) return;

                const double orderPrice = roundToPoint(directCnyBynAsk - CNY_BYN_POINT);

                if (!(orderPrice > 0.0) || !(orderPrice < directCnyBynAsk)) return;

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
        }

        // Отправка выполняется ВНЕ блокировки stateMutex_ и, что важно,
        // вне ветки hasActiveSellOrderLocked(), иначе запрос отмены
        // никогда не покидал бы клиент.
        if (!cancelClOrdID.empty()) {
            sendOrderCancelRequest(cancelClOrdID, cancelOrigClOrdID, cancelQty);
        }
        if (!newClOrdID.empty()) {
            sendNewOrder(newClOrdID, newOrderPrice, ORDER_QUANTITY);
        }
    }

    void sendNewOrder(const string& clOrdID, double price, double quantity) {
        try {
            std::cerr << "[CLIENT] Отправка NewOrderSingle: ClOrdID=" << clOrdID
                      << " Symbol=CNY/BYN Side=SELL"
                      << " Qty=" << formatQuantity(quantity)
                      << " Price=" << formatPrice(price, 4) << std::endl;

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
        } catch (const std::exception& e) {
            std::cerr << "[CLIENT] ОШИБКА отправки NewOrderSingle: "
                      << e.what() << std::endl;
            lock_guard<mutex> lock(stateMutex_);
            if (activeClOrdID == clOrdID) {
                clearActiveOrderLocked();
                resetArbitrageEpisodeLocked();
                lastEvent_ = "Не удалось выставить арбитражный ордер";
                lastEventProfit_ = false;
                lastEventError_ = true;
            }
        } catch (...) {
            std::cerr << "[CLIENT] ОШИБКА отправки NewOrderSingle: неизвестное исключение"
                      << std::endl;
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

    void sendOrderCancelRequest(const string& cancelClOrdID,
                                const string& origClOrdID,
                                double quantity) {
        try {
            std::cerr << "[CLIENT] Отправка OrderCancelRequest"
                      << " OrigClOrdID=" << origClOrdID
                      << " ClOrdID=" << cancelClOrdID
                      << " Symbol=CNY/BYN Side=SELL"
                      << " Qty=" << formatQuantity(quantity) << std::endl;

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

            std::cerr << "[CLIENT] OrderCancelRequest передан в сессию: ClOrdID="
                      << cancelClOrdID << std::endl;
        } catch (const std::exception& e) {
            std::cerr << "[CLIENT] ОШИБКА отправки OrderCancelRequest: "
                      << e.what() << std::endl;
            lock_guard<mutex> lock(stateMutex_);
            if (activeClOrdID == origClOrdID) {
                clearRepriceLocked();
                lastEvent_ = "Не удалось отправить отмену для перестановки";
                lastEventProfit_ = false;
                lastEventError_ = true;
            }
        } catch (...) {
            std::cerr << "[CLIENT] ОШИБКА отправки OrderCancelRequest: неизвестное исключение"
                      << std::endl;
            lock_guard<mutex> lock(stateMutex_);
            if (activeClOrdID == origClOrdID) {
                clearRepriceLocked();
                lastEvent_ = "Не удалось отправить отмену для перестановки";
                lastEventProfit_ = false;
                lastEventError_ = true;
            }
        }
    }

    MarketState* stateForSymbol(const string& symbol) {
        if (symbol == "CNY/BYN") return &cnByn;
        if (symbol == "RUB/BYN") return &rubByn;
        if (symbol == "CNY/RUB") return &cnyRub;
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

    void clearRepriceLocked() {
        repricePending_ = false;
        cancelClOrdID_.clear();
        repriceTargetPrice_ = 0.0;
        // Таймер обнуляем: при следующей перестановке он будет взведён заново.
        repriceSentTime_ = chrono::steady_clock::time_point();
    }

    bool hasActiveSellOrderLocked() const {
        return !activeClOrdID.empty() && activeSide == FIX::Side_SELL;
    }

    void resetArbitrageEpisodeLocked() {
        arbitrageEpisodeUsed_ = false;
    }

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

    bool repricePending_ = false;
    string cancelClOrdID_;
    double repriceTargetPrice_ = 0.0;
    int cancelCounter_ = 0;
    chrono::steady_clock::time_point repriceSentTime_; // === ИСПРАВЛЕНИЕ 2: Таймер ===

    string lastEvent_;
    bool lastEventProfit_ = false;
    bool lastEventError_ = false;

    mutable mutex stateMutex_;
    FIX::SessionID currentSessionID_;
    atomic<bool> running_;
    atomic<bool> autoTradingEnabled_;
};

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
    const double syntheticCnyBynAsk = syntheticValid ? cny.bestAsk * rub.bestAsk : 0.0;

    const bool spreadValid = syntheticValid && cn.isValid;
    const double arbitrageSpread = spreadValid ? cn.bestAsk - syntheticCnyBynAsk : 0.0;

    const bool allValid = cn.isValid && rub.isValid && cny.isValid;
    const bool arbitrageFound = allValid && (arbitrageSpread > ARBITRAGE_THRESHOLD);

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
        return 1;
    }

    return 0;
}
