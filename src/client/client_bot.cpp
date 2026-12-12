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
#include <quickfix/fix44/ExecutionReport.h>

#include <atomic>
#include <chrono>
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
// Неблокирующий ввод с клавиатуры (Linux)
// ============================================================
int kbhit() {
    struct timeval tv = { 0L, 0L };
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(STDIN_FILENO, &fds);
    return select(STDIN_FILENO + 1, &fds, NULL, NULL, &tv) > 0;
}

int getch() {
    struct termios oldt, newt;
    const bool isTerminal = (tcgetattr(STDIN_FILENO, &oldt) == 0);

    if (isTerminal) {
        newt = oldt;
        newt.c_lflag &= ~(ICANON | ECHO);
        tcsetattr(STDIN_FILENO, TCSANOW, &newt);
    }

    const int ch = getchar();

    if (isTerminal) {
        tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
    }

    return ch;
}

namespace {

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
const int RENDER_INTERVAL_MS = 250;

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

        evaluateArbitrage();
    }

    // ============================================================
    // Разбор исполнения и фиксация прибыли
    // ============================================================
    void parseExecutionReport(const FIX::Message& msg) {
        FIX::ExecType execType;
        msg.getField(execType);

        bool isFill = (execType == FIX::ExecType_FILL) ||
                      (execType == FIX::ExecType_TRADE);
        const bool isRejected = (execType == FIX::ExecType_REJECTED);
        const bool isCanceled = (execType == FIX::ExecType_CANCELED);

        if (!isFill && msg.isSetField(FIX::FIELD::OrdStatus)) {
            FIX::OrdStatus ordStatus;
            msg.getField(ordStatus);
            if (ordStatus == FIX::OrdStatus_FILLED) {
                isFill = true;
            }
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

        lock_guard<mutex> lock(stateMutex_);
        if (activeClOrdID.empty() || targetClOrdID != activeClOrdID) {
            return;
        }

        if (isFill) {
            // Синтетическая покупка и цена нашей продажи, зафиксированные
            // в момент обнаружения арбитража.
            const double syntheticBuyPrice = activeSyntheticAsk;
            const double directSellPrice = activeOrderPrice;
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
        } else if (isRejected || isCanceled) {
            lastEvent_ = isRejected
                ? "Арбитражный ордер отклонён сервером"
                : "Арбитражный ордер отменён";
            lastEventProfit_ = false;
            lastEventError_ = true;
            clearActiveOrderLocked();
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

        lastEvent_ = "Отмена арбитражного ордера отклонена";
        lastEventProfit_ = false;
        lastEventError_ = true;
        clearActiveOrderLocked();
    }

    // ============================================================
    // Поиск арбитража и выставление заявки
    // ============================================================
    void evaluateArbitrage() {
        string clOrdID;
        double orderPrice = 0.0;
        double syntheticCnyBynAsk = 0.0;
        double directCnyBynAsk = 0.0;

        {
            lock_guard<mutex> lock(stateMutex_);

            if (!autoTradingEnabled_.load() || !activeClOrdID.empty()) {
                return;
            }
            if (!cnByn.isValid || !rubByn.isValid || !cnyRub.isValid) {
                return;
            }

            syntheticCnyBynAsk = cnyRub.bestAsk * rubByn.bestAsk;

            if (!(syntheticCnyBynAsk < cnByn.bestAsk - ARBITRAGE_THRESHOLD)) {
                return;
            }

            directCnyBynAsk = cnByn.bestAsk;
            orderPrice = directCnyBynAsk - 0.0001;
            clOrdID = "ARB_" + to_string(++orderCounter_);

            activeClOrdID = clOrdID;
            activeOrderPrice = orderPrice;
            activeOrderQty = ORDER_QUANTITY;
            activeSyntheticAsk = syntheticCnyBynAsk;
            activeDirectAsk = directCnyBynAsk;

            ostringstream event;
            event << fixed << setprecision(5)
                  << "[ARB] Синтетический ask: " << syntheticCnyBynAsk
                  << " | Прямой ask: " << directCnyBynAsk
                  << " | Спред: " << (directCnyBynAsk - syntheticCnyBynAsk)
                  << " | SELL CNY/BYN @ " << orderPrice;
            lastEvent_ = event.str();
            lastEventProfit_ = false;
            lastEventError_ = false;
        }

        try {
            FIX44::NewOrderSingle order(
                FIX::ClOrdID(clOrdID),
                FIX::Side(FIX::Side_SELL),
                FIX::TransactTime(),
                FIX::OrdType(FIX::OrdType_LIMIT));

            order.set(FIX::Symbol("CNY/BYN"));
            order.set(FIX::OrderQty(ORDER_QUANTITY));
            order.set(FIX::Price(orderPrice));
            order.set(FIX::TimeInForce(FIX::TimeInForce_GOOD_TILL_CANCEL));
            order.set(FIX::HandlInst('1'));

            FIX::Session::sendToTarget(order, currentSessionID_);
        } catch (...) {
            lock_guard<mutex> lock(stateMutex_);
            if (activeClOrdID == clOrdID) {
                clearActiveOrderLocked();
                lastEvent_ = "Не удалось выставить арбитражный ордер";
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
    }

    // ============================================================
    // Состояние
    // ============================================================
    MarketState cnByn;
    MarketState rubByn;
    MarketState cnyRub;

    string activeClOrdID;
    double activeOrderPrice = 0.0;
    double activeOrderQty = 0.0;
    double activeSyntheticAsk = 0.0;
    double activeDirectAsk = 0.0;
    int orderCounter_ = 0;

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
    bool paused = false;
    string activeID;
    string activeEvent;
    bool eventProfit = false;
    bool eventError = false;
    double activePrice = 0.0;
    double activeQty = 0.0;
    double activeSynthetic = 0.0;
    double activeDirect = 0.0;

    {
        lock_guard<mutex> lock(stateMutex_);
        cn = cnByn;
        rub = rubByn;
        cny = cnyRub;

        activeOrder = !activeClOrdID.empty();
        activeID = activeClOrdID;
        activePrice = activeOrderPrice;
        activeQty = activeOrderQty;
        activeSynthetic = activeSyntheticAsk;
        activeDirect = activeDirectAsk;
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
        status = paused
            ? "Ордер активен (автоторговля на паузе)"
            : "Ордер активен";
        statusColor = COLOR_YELLOW;
    } else if (!allValid) {
        status = "Ожидание данных";
        statusColor = COLOR_GRAY;
    } else if (paused) {
        status = "Пауза";
        statusColor = COLOR_YELLOW;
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
        frame << COLOR_RESET;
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
    frame << " [q] Выход    [p] Пауза/возобновление\n";
    frame << COLOR_CYAN << COLOR_BOLD
          << "============================================================\n"
          << COLOR_RESET;

    cout << CLEAR_SCREEN << frame.str() << flush;
}

// ============================================================
// Точка входа
// ============================================================
int main() {
    try {
        FIX::SessionSettings settings("config/client.cfg");
        ArbitrageBot bot;
        FIX::FileStoreFactory storeFactory("client_data");
        FIX::FileLogFactory logFactory("client_log");
        FIX::SocketInitiator initiator(bot, storeFactory, settings, logFactory);

        initiator.start();

        chrono::steady_clock::time_point lastRender =
            chrono::steady_clock::now() - chrono::milliseconds(RENDER_INTERVAL_MS);

        while (bot.isRunning()) {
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

            if (now - lastRender >= chrono::milliseconds(RENDER_INTERVAL_MS)) {
                bot.displayStatus();
                lastRender = now;
            }

            this_thread::sleep_for(chrono::milliseconds(50));
        }

        initiator.stop();
    } catch (...) {
        // Чистый вывод: никаких сообщений об ошибках в терминал.
        return 1;
    }

    return 0;
}
