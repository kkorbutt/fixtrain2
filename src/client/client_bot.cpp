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
#include <quickfix/fix44/OrderCancelReject.h>
#include <quickfix/fix44/ExecutionReport.h>

#include <iostream>
#include <iomanip>
#include <thread>
#include <chrono>
#include <atomic>
#include <string>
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

char getch() {
    struct termios oldt, newt;
    char ch;
    tcgetattr(STDIN_FILENO, &oldt);
    newt = oldt;
    newt.c_lflag &= ~(ICANON | ECHO);
    tcsetattr(STDIN_FILENO, TCSANOW, &newt);
    ch = getchar();
    tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
    return ch;
}

// ============================================================
// ANSI цвета для консоли
// ============================================================
const string COLOR_RESET  = "\033[0m";
const string COLOR_GREEN  = "\033[32m";
const string COLOR_RED    = "\033[31m";
const string COLOR_YELLOW = "\033[33m";
const string COLOR_CYAN   = "\033[36m";
const string COLOR_BOLD   = "\033[1m";

// ============================================================
// Класс торгового бота
// ============================================================
class TradingBot : public FIX::Application {
private:
    atomic<bool> running{true};

    // Состояние рынка
    double bestBid = 0.0;
    double bestOffer = 0.0;
    double lastBestBid = 0.0;
    double lastBestOffer = 0.0;

    // Состояние активного ордера
    string activeClOrdID = "";
    FIX::Side activeSide = FIX::Side_BUY;
    double activePrice = 0.0;
    int orderCounter = 0;

    // Флаг авто-перестановки ордеров
    bool autoReissueEnabled = true;

    // Текущая FIX-сессия
    FIX::SessionID currentSessionID;
    bool sessionActive = false;

public:
    // === ПУБЛИЧНЫЕ МЕТОДЫ УПРАВЛЕНИЯ ===
    bool isRunning() const { return running; }
    void stop() { running = false; }

    void cmdBuy() {
        if (!sessionActive) {
            cout << COLOR_YELLOW << "[!] Сессия ещё не установлена, подождите..." << COLOR_RESET << endl;
            return;
        }
        if (!activeClOrdID.empty()) {
            cout << COLOR_YELLOW << "[!] Сначала отмените текущий ордер (клавиша 'k')" << COLOR_RESET << endl;
            return;
        }
        if (bestBid == 0.0) {
            cout << COLOR_YELLOW << "[!] Дождитесь получения рыночных данных" << COLOR_RESET << endl;
            return;
        }
        
        autoReissueEnabled = true;
        placeLimitOrder(FIX::Side_BUY, bestBid + 0.0001);
    }

    void cmdSell() {
        if (!sessionActive) {
            cout << COLOR_YELLOW << "[!] Сессия ещё не установлена, подождите..." << COLOR_RESET << endl;
            return;
        }
        if (!activeClOrdID.empty()) {
            cout << COLOR_YELLOW << "[!] Сначала отмените текущий ордер (клавиша 'k')" << COLOR_RESET << endl;
            return;
        }
        if (bestOffer == 0.0) {
            cout << COLOR_YELLOW << "[!] Дождитесь получения рыночных данных" << COLOR_RESET << endl;
            return;
        }
        
        autoReissueEnabled = true;
        placeLimitOrder(FIX::Side_SELL, bestOffer - 0.0001);
    }

    void cmdCancel() {
        if (!sessionActive) {
            cout << COLOR_YELLOW << "[!] Сессия ещё не установлена" << COLOR_RESET << endl;
            return;
        }
        
        autoReissueEnabled = false;
        cout << COLOR_YELLOW << "[STOP] Авто-перестановка отключена" << COLOR_RESET << endl;
        cancelActiveOrder();
    }

    // === НОВАЯ КОМАНДА: принудительный сброс состояния ===
    void cmdForceReset() {
        cout << COLOR_RED << "[FORCE RESET] Принудительный сброс состояния ордера" << COLOR_RESET << endl;
        activeClOrdID = "";
        autoReissueEnabled = false;
        displayStatus();
    }

    // ============================================================
    // Колбэки FIX::Application
    // ============================================================
    void onCreate(const FIX::SessionID&) override {}

    void onLogon(const FIX::SessionID& sessionID) override {
        currentSessionID = sessionID;
        sessionActive = true;
        cout << COLOR_GREEN << "[LOGON] Подключено к симулятору!" << COLOR_RESET << endl;
        subscribeToMarketData();
    }

    void onLogout(const FIX::SessionID&) override {
        sessionActive = false;
        cout << COLOR_YELLOW << "[LOGOUT] Отключено от симулятора" << COLOR_RESET << endl;
    }

    void fromApp(const FIX::Message& message, const FIX::SessionID&)
        throw(FIX::FieldNotFound, FIX::IncorrectDataFormat,
              FIX::IncorrectTagValue, FIX::UnsupportedMessageType) override {

        FIX::MsgType msgType;
        message.getHeader().getField(msgType);
        string type = msgType.getString();

        if (type == "W") {
            parseMarketData(message);
        } else if (type == "8") {
            parseExecutionReport(message);
        } else if (type == "9") {
            // OrderCancelReject — отказ в отмене ордера
            parseOrderCancelReject(message);
        } else if (type == "3") {
            cout << COLOR_RED << "[REJECT] Сообщение отклонено сервером" << COLOR_RESET << endl;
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
    // Подписка на рыночные данные
    // ============================================================
    void subscribeToMarketData() {
        FIX44::MarketDataRequest req(
            FIX::MDReqID("BOT_REQ_1"),
            FIX::SubscriptionRequestType(FIX::SubscriptionRequestType_SNAPSHOT_PLUS_UPDATES),
            FIX::MarketDepth(0)
        );

        FIX44::MarketDataRequest::NoMDEntryTypes bidGroup;
        bidGroup.set(FIX::MDEntryType(FIX::MDEntryType_BID));
        req.addGroup(bidGroup);

        FIX44::MarketDataRequest::NoMDEntryTypes offerGroup;
        offerGroup.set(FIX::MDEntryType(FIX::MDEntryType_OFFER));
        req.addGroup(offerGroup);

        FIX44::MarketDataRequest::NoRelatedSym symGroup;
        symGroup.set(FIX::Symbol("EUR/USD"));
        req.addGroup(symGroup);

        FIX::Session::sendToTarget(req, currentSessionID);
        cout << COLOR_CYAN << "[INFO] Подписались на EUR/USD" << COLOR_RESET << endl;
    }

    // ============================================================
    // Парсинг рыночных данных
    // ============================================================
    void parseMarketData(const FIX::Message& msg) {
        FIX::NoMDEntries noEntries;
        msg.getField(noEntries);

        double newBid = 0.0, newOffer = 0.0;

        for (int i = 1; i <= noEntries; ++i) {
            FIX44::MarketDataSnapshotFullRefresh::NoMDEntries group;
            msg.getGroup(i, group);

            FIX::MDEntryType entryType;
            group.getField(entryType);

            FIX::MDEntryPx price;
            group.getField(price);

            if (entryType == FIX::MDEntryType_BID && newBid == 0.0) {
                newBid = price;
            } else if (entryType == FIX::MDEntryType_OFFER && newOffer == 0.0) {
                newOffer = price;
            }
        }

        if (newBid > 0.0) bestBid = newBid;
        if (newOffer > 0.0) bestOffer = newOffer;

        // Авто-перестановка ордера при сдвиге рынка
        if ((bestBid != lastBestBid || bestOffer != lastBestOffer) && !activeClOrdID.empty()) {
            if (autoReissueEnabled) {
                cout << COLOR_YELLOW << "[AUTO] Рынок сдвинулся! Переставляем ордер..." << COLOR_RESET << endl;
                cancelActiveOrder();
                this_thread::sleep_for(chrono::milliseconds(150));
                reissueActiveOrder();
            } else {
                cout << COLOR_YELLOW << "[AUTO] Рынок сдвинулся, но авто-перестановка отключена" << COLOR_RESET << endl;
            }
        }

        lastBestBid = bestBid;
        lastBestOffer = bestOffer;
        displayStatus();
    }

    // ============================================================
    // Парсинг отчетов об исполнении
    // ============================================================
    void parseExecutionReport(const FIX::Message& msg) {
        FIX::ExecType execType;
        msg.getField(execType);

        // === ИСПРАВЛЕНИЕ: используем OrigClOrdID для поиска оригинального ордера ===
        string targetOrdID = "";
        
        if (msg.isSetField(FIX::FIELD::OrigClOrdID)) {
            FIX::OrigClOrdID origClOrdID;
            msg.getField(origClOrdID);
            targetOrdID = origClOrdID.getString();
        }
        
        // Если OrigClOrdID нет (например, для NEW или FILL), используем ClOrdID
        if (targetOrdID.empty()) {
            FIX::ClOrdID clOrdID;
            msg.getField(clOrdID);
            targetOrdID = clOrdID.getString();
        }

        if (execType == FIX::ExecType_NEW) {
            cout << COLOR_GREEN << "[OK] Ордер " << targetOrdID << " принят биржей." << COLOR_RESET << endl;
        } else if (execType == FIX::ExecType_CANCELED || execType == FIX::ExecType_DONE_FOR_DAY) {
            cout << COLOR_YELLOW << "[CANCEL] Ордер " << targetOrdID << " отменен." << COLOR_RESET << endl;
            // === ИСПРАВЛЕНИЕ: сравниваем с OrigClOrdID, а не с ClOrdID ===
            if (activeClOrdID == targetOrdID) {
                activeClOrdID = "";
                cout << COLOR_YELLOW << "[INFO] Состояние ордера очищено" << COLOR_RESET << endl;
            }
        } else if (execType == FIX::ExecType_REPLACED) {
            // Ордер был заменён (модифицирован)
            cout << COLOR_CYAN << "[REPLACE] Ордер " << targetOrdID << " модифицирован." << COLOR_RESET << endl;
        } else if (execType == FIX::ExecType_FILL || execType == FIX::ExecType_PARTIAL_FILL) {
            FIX::LastPx lastPx;
            msg.getField(lastPx);
            
            FIX::LastQty lastQty;
            double qtyValue = 0;
            if (msg.isSetField(FIX::FIELD::LastQty)) {
                msg.getField(lastQty);
                qtyValue = lastQty;
            }
            
            cout << COLOR_GREEN << "[FILL] Исполнено по цене " << lastPx 
                 << ", объём " << qtyValue << COLOR_RESET << endl;
            
            // Проверяем, всё ли исполнено
            FIX::LeavesQty leavesQty;
            if (msg.isSetField(FIX::FIELD::LeavesQty)) {
                msg.getField(leavesQty);
                if (leavesQty == 0) {
                    activeClOrdID = "";
                    cout << COLOR_GREEN << "[INFO] Ордер полностью исполнен" << COLOR_RESET << endl;
                }
            } else {
                activeClOrdID = "";
            }
        } else if (execType == FIX::ExecType_REJECTED) {
            FIX::Text text;
            if (msg.isSetField(FIX::FIELD::Text)) {
                msg.getField(text);
                cout << COLOR_RED << "[REJECT] Ордер отклонен: " << text.getString() << COLOR_RESET << endl;
            } else {
                cout << COLOR_RED << "[REJECT] Ордер отклонен" << COLOR_RESET << endl;
            }
            activeClOrdID = "";
        }
        displayStatus();
    }

    // ============================================================
    // НОВОЕ: Обработка отказа в отмене ордера
    // ============================================================
    void parseOrderCancelReject(const FIX::Message& msg) {
        cout << COLOR_RED << "[CANCEL REJECT] Отказ в отмене ордера" << COLOR_RESET << endl;
        
        string origId = "";
        if (msg.isSetField(FIX::FIELD::OrigClOrdID)) {
            FIX::OrigClOrdID origClOrdID;
            msg.getField(origClOrdID);
            origId = origClOrdID.getString();
            cout << "  OrigClOrdID: " << origId << endl;
        }
        
        if (msg.isSetField(FIX::FIELD::CxlRejReason)) {
            FIX::CxlRejReason reason;
            msg.getField(reason);
            cout << "  Причина: " << reason.getString() << endl;
        }
        
        if (msg.isSetField(FIX::FIELD::Text)) {
            FIX::Text text;
            msg.getField(text);
            cout << "  Текст: " << text.getString() << endl;
        }
        
        // Если отказ пришёл для нашего активного ордера, очищаем состояние
        if (!origId.empty() && activeClOrdID == origId) {
            cout << COLOR_YELLOW << "[INFO] Ордер уже не существует, сбрасываем состояние" << COLOR_RESET << endl;
            activeClOrdID = "";
        }
        
        displayStatus();
    }

    // ============================================================
    // Выставление лимитного ордера
    // ============================================================
    void placeLimitOrder(FIX::Side side, double price) {
        orderCounter++;
        activeClOrdID = "BOT_" + to_string(orderCounter);
        activeSide = side;
        activePrice = price;

        FIX44::NewOrderSingle order(
            FIX::ClOrdID(activeClOrdID),
            side,
            FIX::TransactTime(),
            FIX::OrdType(FIX::OrdType_LIMIT)
        );

        order.set(FIX::Symbol("EUR/USD"));
        order.set(FIX::OrderQty(1000000));
        order.set(FIX::Price(price));
        order.set(FIX::TimeInForce(FIX::TimeInForce_GOOD_TILL_CANCEL));
        order.set(FIX::HandlInst('1'));

        cout << (side == FIX::Side_BUY ? COLOR_GREEN : COLOR_RED)
             << "[ACTION] " << (side == FIX::Side_BUY ? "BUY" : "SELL")
             << " Limit @ " << fixed << setprecision(5) << price 
             << " (ID: " << activeClOrdID << ")" << COLOR_RESET << endl;

        FIX::Session::sendToTarget(order, currentSessionID);
    }

    // ============================================================
    // Отмена активного ордера
    // ============================================================
    void cancelActiveOrder() {
        if (activeClOrdID.empty()) {
            cout << COLOR_YELLOW << "[INFO] Нет активных ордеров" << COLOR_RESET << endl;
            return;
        }

        FIX44::OrderCancelRequest cancelReq(
            FIX::OrigClOrdID(activeClOrdID),
            FIX::ClOrdID("CXL_" + activeClOrdID),
            activeSide,
            FIX::TransactTime()
        );
        cancelReq.set(FIX::Symbol("EUR/USD"));

        cout << COLOR_YELLOW << "[ACTION] Отмена ордера " << activeClOrdID << COLOR_RESET << endl;
        FIX::Session::sendToTarget(cancelReq, currentSessionID);
    }

    // ============================================================
    // Перевыставление ордера по новой цене
    // ============================================================
    void reissueActiveOrder() {
        if (activeSide == FIX::Side_BUY) {
            placeLimitOrder(FIX::Side_BUY, bestBid + 0.0001);
        } else {
            placeLimitOrder(FIX::Side_SELL, bestOffer - 0.0001);
        }
    }

    // ============================================================
    // Отрисовка статуса в консоли
    // ============================================================
    void displayStatus() {
        cout << "\033[2J\033[H";
        cout << COLOR_CYAN << COLOR_BOLD;
        cout << "========================================================" << endl;
        cout << "           FIX TRADING BOT (Клиент)" << endl;
        cout << "========================================================" << COLOR_RESET << endl;

        cout << "Рынок EUR/USD:" << endl;
        cout << "  Лучший BID:   " << COLOR_GREEN << COLOR_BOLD
             << fixed << setprecision(5) << bestBid << COLOR_RESET << endl;
        cout << "  Лучший OFFER: " << COLOR_RED << COLOR_BOLD
             << fixed << setprecision(5) << bestOffer << COLOR_RESET << endl;
        cout << "--------------------------------------------------------" << endl;

        if (!activeClOrdID.empty()) {
            string sideStr = (activeSide == FIX::Side_BUY) ? "BUY (Покупка)" : "SELL (Продажа)";
            string color = (activeSide == FIX::Side_BUY) ? COLOR_GREEN : COLOR_RED;
            cout << COLOR_BOLD << "ВАШ АКТИВНЫЙ ОРДЕР:" << COLOR_RESET << endl;
            cout << "  ID:      " << color << activeClOrdID << COLOR_RESET << endl;
            cout << "  Сторона: " << color << sideStr << COLOR_RESET << endl;
            cout << "  Цена:    " << color << fixed << setprecision(5) << activePrice << COLOR_RESET << endl;
        } else {
            cout << "ВАШ ОРДЕР: " << COLOR_YELLOW << "Нет активных ордеров" << COLOR_RESET << endl;
        }

        cout << "--------------------------------------------------------" << endl;
        cout << "Авто-перестановка: ";
        if (autoReissueEnabled) {
            cout << COLOR_GREEN << "ВКЛЮЧЕНА" << COLOR_RESET << endl;
        } else {
            cout << COLOR_RED << "ОТКЛЮЧЕНА" << COLOR_RESET << endl;
        }

        cout << "--------------------------------------------------------" << endl;
        cout << "Управление:" << endl;
        cout << "  [" << COLOR_GREEN << "b" << COLOR_RESET << "] - Купить на 1 пункт выше лучшего Bid" << endl;
        cout << "  [" << COLOR_RED << "s" << COLOR_RESET << "] - Продать на 1 пункт ниже лучшего Offer" << endl;
        cout << "  [" << COLOR_YELLOW << "k" << COLOR_RESET << "] - Отменить ордер и отключить авто-перестановку" << endl;
        cout << "  [" << COLOR_RED << "x" << COLOR_RESET << "] - Принудительный сброс состояния (если завис)" << endl;
        cout << "  [" << COLOR_CYAN << "q" << COLOR_RESET << "] - Выход из программы" << endl;
        cout << COLOR_CYAN << COLOR_BOLD;
        cout << "========================================================" << COLOR_RESET << endl;
    }
};

// ============================================================
// Точка входа
// ============================================================
int main() {
    try {
        cout << "Запуск клиента..." << endl;

        FIX::SessionSettings settings("config/client.cfg");
        TradingBot bot;
        FIX::FileStoreFactory storeFactory("client_data");
        FIX::FileLogFactory logFactory("client_log");
        FIX::SocketInitiator initiator(bot, storeFactory, settings, logFactory);

        initiator.start();

        while (bot.isRunning()) {
            if (kbhit()) {
                char ch = getch();
                if (ch == 'b' || ch == 'B') {
                    bot.cmdBuy();
                } else if (ch == 's' || ch == 'S') {
                    bot.cmdSell();
                } else if (ch == 'k' || ch == 'K') {
                    bot.cmdCancel();
                } else if (ch == 'x' || ch == 'X') {
                    // Новая команда — принудительный сброс
                    bot.cmdForceReset();
                } else if (ch == 'q' || ch == 'Q') {
                    cout << COLOR_YELLOW << "Завершение работы..." << COLOR_RESET << endl;
                    bot.stop();
                    break;
                }
            }
            this_thread::sleep_for(chrono::milliseconds(50));
        }

        initiator.stop();
        cout << COLOR_GREEN << "[OK] Клиент остановлен корректно" << COLOR_RESET << endl;
    } catch (exception& e) {
        cerr << "[FATAL] " << e.what() << endl;
        return 1;
    }

    return 0;
}
