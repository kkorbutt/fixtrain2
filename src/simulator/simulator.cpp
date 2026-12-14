#include <quickfix/Application.h>
#include <quickfix/SessionSettings.h>
#include <quickfix/FileStore.h>
#include <quickfix/FileLog.h>
#include <quickfix/SocketAcceptor.h>
#include <quickfix/Session.h>
#include <quickfix/Exceptions.h>
#include <quickfix/fix44/MarketDataRequest.h>
#include <quickfix/fix44/MarketDataRequestReject.h>
#include <quickfix/fix44/MarketDataSnapshotFullRefresh.h>
#include <quickfix/fix44/ExecutionReport.h>
#include <quickfix/fix44/OrderCancelRequest.h>
#include <quickfix/fix44/OrderCancelReject.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <exception>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <sys/select.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace std;

namespace {

// Единственные управляющие последовательности, которые попадают в терминал:
// полная очистка экрана, перевод курсора в левый верхний угол и цвета.
const char* const CLEAR_SCREEN = "\033[2J\033[H";
const char* const COLOR_RESET = "\033[0m";
const char* const COLOR_GREEN = "\033[32m";
const char* const COLOR_BOLD_GREEN = "\033[1;32m";

// ============================================================
// Настройки скорости работы и обновления экрана.
// Все значения заданы в миллисекундах. При необходимости их можно
// переопределить при сборке, например:
//   cmake -DCMAKE_CXX_FLAGS="-DSIM_MARKET_TICK_MS=500"
// ============================================================

// Скорость работы: как часто пересчитываются стаканы и клиентам
// рассылаются свежие FIX-снимки (MarketDataSnapshotFullRefresh).
#ifndef SIM_MARKET_TICK_MS
#define SIM_MARKET_TICK_MS 2000
#endif

// Скорость работы внешнего LP: как часто обновляется котировка CNY/RUB.
#ifndef SIM_LP_TICK_MS
#define SIM_LP_TICK_MS 2000
#endif

// Скорость обновления экрана: как часто перерисовывается консоль.
// Экран может обновляться чаще тика рынка — так заявки бота и
// изменение котировок видны без задержки.
#ifndef SIM_RENDER_INTERVAL_MS
#define SIM_RENDER_INTERVAL_MS 500
#endif

// Пауза между приёмом заявки и проверкой возможности исполнения.
// За это время заявка успевает отрисоваться в стакане как активная.
// Лимитные заявки, не пересекающие рынок, остаются в стакане.
#ifndef SIM_ORDER_EXEC_DELAY_MS
#define SIM_ORDER_EXEC_DELAY_MS 100
#endif

// Сколько исполненная или отменённая заявка остаётся видимой в стакане.
#ifndef SIM_ORDER_RETENTION_MS
#define SIM_ORDER_RETENTION_MS 15000
#endif

// Скорость работы основного цикла: как часто опрашивается клавиатура.
#ifndef SIM_KEY_POLL_MS
#define SIM_KEY_POLL_MS 50
#endif

// Шаг прерываемого сна: определяет, как быстро нажатие q останавливает
// приложение (не приходится ждать полный интервал обновления).
#ifndef SIM_SLEEP_SLICE_MS
#define SIM_SLEEP_SLICE_MS 50
#endif

static_assert(SIM_MARKET_TICK_MS > 0, "SIM_MARKET_TICK_MS must be positive");
static_assert(SIM_LP_TICK_MS > 0, "SIM_LP_TICK_MS must be positive");
static_assert(SIM_RENDER_INTERVAL_MS > 0, "SIM_RENDER_INTERVAL_MS must be positive");
static_assert(SIM_ORDER_EXEC_DELAY_MS >= 0, "SIM_ORDER_EXEC_DELAY_MS must be non-negative");
static_assert(SIM_ORDER_RETENTION_MS >= 0, "SIM_ORDER_RETENTION_MS must be non-negative");
static_assert(SIM_KEY_POLL_MS > 0, "SIM_KEY_POLL_MS must be positive");
static_assert(SIM_SLEEP_SLICE_MS > 0, "SIM_SLEEP_SLICE_MS must be positive");

const int BOOK_DEPTH = 5;
const size_t DISPLAY_WIDTH = 64;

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

// Чтение одного символа без Enter.
int getch() {
    unsigned char ch = 0;
    const ssize_t bytesRead = ::read(STDIN_FILENO, &ch, 1);
    if (bytesRead <= 0) {
        return EOF;
    }
    return static_cast<int>(ch);
}

// Терминал переводится в неканонический режим на всё время работы,
// чтобы одиночное нажатие q срабатывало без Enter. Для ввода курса
// символы читаются по одному, эхо и Backspace обрабатываются вручную.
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

// Чтение строки целиком. Используется тот же файловый дескриптор stdin,
// что и в getch(), чтобы введённые после Enter символы (например, q)
// не терялись во внутренних буферах stdio.
bool readLineFromStdin(string& line) {
    line.clear();

    while (true) {
        const int ch = getch();
        if (ch == EOF) {
            return false;
        }
        if (ch == '\n' || ch == '\r') {
            cout << '\n' << flush;
            return true;
        }
        if (ch == 127 || ch == 8) {
            if (!line.empty()) {
                line.erase(line.size() - 1);
                cout << "\b \b" << flush;
            }
            continue;
        }
        if (ch < 32) {
            continue;
        }

        line.push_back(static_cast<char>(ch));
        cout << static_cast<char>(ch) << flush;
    }
}

// Количество символов UTF-8 (а не байт). Нужно для ровных рамок стакана.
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

// Повторение UTF-8 строки заданное число раз.
string repeatUtf8(const string& text, size_t count) {
    string result;
    result.reserve(text.size() * count);
    for (size_t i = 0; i < count; ++i) {
        result += text;
    }
    return result;
}

// Строка внутри рамки стакана.
string boxLine(const string& content, size_t width) {
    const size_t contentLength = utf8Length(content);
    string padded = content;
    if (contentLength < width) {
        padded.append(width - contentLength, ' ');
    }
    return "║ " + padded + " ║";
}

// Строка стакана с цветом. ANSI-коды добавляются после выравнивания,
// поэтому рамка остаётся ровной.
string boxLineColored(const string& content, const char* color, size_t width) {
    const size_t contentLength = utf8Length(content);
    string padded = content;
    if (contentLength < width) {
        padded.append(width - contentLength, ' ');
    }
    return "║ " + string(color) + padded + COLOR_RESET + " ║";
}

string formatPrice(double price, int precision) {
    ostringstream out;
    out << fixed << setprecision(precision) << price;
    return out.str();
}

string formatVolume(long volume) {
    bool negative = volume < 0;
    unsigned long long value = negative
        ? static_cast<unsigned long long>(-(volume + 1)) + 1ULL
        : static_cast<unsigned long long>(volume);

    string digits = to_string(value);
    string result;
    int groupCounter = 0;

    for (int i = static_cast<int>(digits.size()) - 1; i >= 0; --i) {
        result.push_back(digits[static_cast<size_t>(i)]);
        ++groupCounter;
        if (groupCounter == 3 && i > 0) {
            result.push_back(' ');
            groupCounter = 0;
        }
    }

    if (negative) {
        result.push_back('-');
    }

    reverse(result.begin(), result.end());
    return result;
}

string trim(const string& text) {
    const char* const whitespace = " \t\r\n";
    const size_t first = text.find_first_not_of(whitespace);
    if (first == string::npos) {
        return string();
    }
    const size_t last = text.find_last_not_of(whitespace);
    return text.substr(first, last - first + 1);
}

// Сон, который прерывается при остановке приложения. Нужен, чтобы
// нажатие q завершало программу сразу, а не через полный интервал
// обновления рынка или экрана.
void sleepWhileRunning(const atomic<bool>& running, int milliseconds) {
    const int stepMs = SIM_SLEEP_SLICE_MS;

    for (int elapsed = 0; elapsed < milliseconds && running.load(); elapsed += stepMs) {
        const int remaining = milliseconds - elapsed;
        this_thread::sleep_for(chrono::milliseconds(min(stepMs, remaining)));
    }
}

// Следующий момент срабатывания периодического таймера. Если поток
// проснулся позже расчётного времени, пропущенные тики не догоняются
// пачкой — отсчёт начинается от текущего момента.
chrono::steady_clock::time_point nextDeadline(chrono::steady_clock::time_point previous,
                                              chrono::steady_clock::time_point now,
                                              int intervalMs) {
    const chrono::steady_clock::time_point next =
        previous + chrono::milliseconds(intervalMs);
    if (next <= now) {
        return now + chrono::milliseconds(intervalMs);
    }
    return next;
}

} // namespace

// ============================================================
// Структура уровня стакана
// ============================================================
struct OrderBookLevel {
    double price;
    long volume;
};

// ============================================================
// Заявка бота для отображения в стакане (зелёным цветом)
// ============================================================
struct BotOrderDisplay {
    bool buy;
    double price;
    long quantity;
    bool active;

    BotOrderDisplay()
        : buy(false), price(0.0), quantity(0), active(false) {}
};

// ============================================================
// Биржевой стакан одного инструмента
// ============================================================
class OrderBook {
public:
    OrderBook(const string& symbol,
              double midPrice,
              double tickSize,
              double spread,
              int depth,
              long minVolume,
              long maxVolume,
              long volumeStep,
              int pricePrecision,
              unsigned int seed)
        : symbol_(symbol),
          midPrice_(midPrice),
          anchorPrice_(midPrice),
          tickSize_(tickSize),
          spread_(spread),
          depth_(depth > 0 ? depth : 1),
          pricePrecision_(pricePrecision),
          minVolume_(minVolume),
          maxVolume_(maxVolume),
          volumeStep_(volumeStep > 0 ? volumeStep : 1),
          rng_(seed) {
        generateInitialBook();
    }

    void generateInitialBook() {
        bids_.clear();
        offers_.clear();

        for (int i = 0; i < depth_; ++i) {
            OrderBookLevel bid;
            bid.price = roundToTick(midPrice_ - spread_ / 2.0 - i * tickSize_);
            bid.volume = randomVolume();
            bids_.push_back(bid);

            OrderBookLevel offer;
            offer.price = roundToTick(midPrice_ + spread_ / 2.0 + i * tickSize_);
            offer.volume = randomVolume();
            offers_.push_back(offer);
        }
    }

    void update() {
        // Небольшой случайный сдвиг с возвратом к начальной цене.
        uniform_real_distribution<double> priceStep(-1.5, 1.5);
        const double meanReversion = (anchorPrice_ - midPrice_) * 0.02;
        midPrice_ = roundToTick(midPrice_ + priceStep(rng_) * tickSize_ + meanReversion);

        const double minMid = anchorPrice_ * 0.95;
        const double maxMid = anchorPrice_ * 1.05;
        if (midPrice_ < minMid) {
            midPrice_ = minMid;
        }
        if (midPrice_ > maxMid) {
            midPrice_ = maxMid;
        }

        uniform_int_distribution<long> volumeStep(-4, 4);

        for (size_t i = 0; i < bids_.size(); ++i) {
            bids_[i].price = roundToTick(
                midPrice_ - spread_ / 2.0 - static_cast<double>(i) * tickSize_);
            bids_[i].volume += volumeStep(rng_) * volumeStep_;
            bids_[i].volume = clampVolume(bids_[i].volume);
        }

        for (size_t i = 0; i < offers_.size(); ++i) {
            offers_[i].price = roundToTick(
                midPrice_ + spread_ / 2.0 + static_cast<double>(i) * tickSize_);
            offers_[i].volume += volumeStep(rng_) * volumeStep_;
            offers_[i].volume = clampVolume(offers_[i].volume);
        }
    }

    double getBestBid() const {
        return bids_.empty() ? 0.0 : bids_.front().price;
    }

    double getBestOffer() const {
        return offers_.empty() ? 0.0 : offers_.front().price;
    }

    const vector<OrderBookLevel>& getBids() const {
        return bids_;
    }

    const vector<OrderBookLevel>& getOffers() const {
        return offers_;
    }

    // Отрисовка стакана.
    // ВАЖНО: Bid всегда выводится СВЕРХУ, Offer/Ask всегда СНИЗУ.
    // Полная очистка экрана выполняется один раз перед общим кадром.
    // Заявки бота добавляются в соответствующие стороны и выводятся зелёным.
    void display(ostream& out, const vector<BotOrderDisplay>& botOrders) const {
        const string topBorder = "╔" + repeatUtf8("═", DISPLAY_WIDTH + 2) + "╗";
        const string middleBorder = "╠" + repeatUtf8("═", DISPLAY_WIDTH + 2) + "╣";
        const string divider = "╟" + repeatUtf8("─", DISPLAY_WIDTH + 2) + "╢";
        const string bottomBorder = "╚" + repeatUtf8("═", DISPLAY_WIDTH + 2) + "╝";

        out << topBorder << '\n';
        out << boxLine(symbol_ + " ORDER BOOK", DISPLAY_WIDTH) << '\n';
        out << middleBorder << '\n';

        // ----- BID (Покупка): верхняя часть стакана -----
        out << boxLine("BID (Покупка)", DISPLAY_WIDTH) << '\n';
        out << boxLine("             Price             │            Volume", DISPLAY_WIDTH) << '\n';
        out << divider << '\n';

        for (size_t i = 0; i < bids_.size(); ++i) {
            out << boxLine(makeDisplayRow(bids_[i].price, bids_[i].volume, false),
                           DISPLAY_WIDTH) << '\n';
        }

        for (size_t i = 0; i < botOrders.size(); ++i) {
            if (!botOrders[i].buy) {
                continue;
            }
            const char* color = botOrders[i].active ? COLOR_BOLD_GREEN : COLOR_GREEN;
            out << boxLineColored(
                       makeDisplayRow(botOrders[i].price, botOrders[i].quantity, true),
                       color, DISPLAY_WIDTH) << '\n';
        }

        out << divider << '\n';

        // ----- OFFER (Продажа): нижняя часть стакана -----
        out << boxLine("OFFER (Продажа)", DISPLAY_WIDTH) << '\n';
        out << boxLine("             Price             │            Volume", DISPLAY_WIDTH) << '\n';
        out << divider << '\n';

        for (size_t i = 0; i < offers_.size(); ++i) {
            out << boxLine(makeDisplayRow(offers_[i].price, offers_[i].volume, false),
                           DISPLAY_WIDTH) << '\n';
        }

        for (size_t i = 0; i < botOrders.size(); ++i) {
            if (botOrders[i].buy) {
                continue;
            }
            const char* color = botOrders[i].active ? COLOR_BOLD_GREEN : COLOR_GREEN;
            out << boxLineColored(
                       makeDisplayRow(botOrders[i].price, botOrders[i].quantity, true),
                       color, DISPLAY_WIDTH) << '\n';
        }

        out << middleBorder << '\n';

        ostringstream summary;
        summary << "Spread: "
                << formatPrice(getBestOffer() - getBestBid(), pricePrecision_)
                << "      │      Mid: "
                << formatPrice(midPrice_, pricePrecision_);
        out << boxLine(summary.str(), DISPLAY_WIDTH) << '\n';
        out << boxLine("▶ — заявка бота (зелёным)", DISPLAY_WIDTH) << '\n';
        out << bottomBorder << '\n';
        out << '\n';
    }

private:
    // Строка уровня стакана. У заявки бота слева стоит маркер ▶,
    // поэтому ширина колонок остаётся такой же, как у рыночных уровней.
    string makeDisplayRow(double price, long volume, bool botOrder) const {
        ostringstream row;
        row << (botOrder ? "▶ " : "  ")
            << right << setw(26)
            << formatPrice(price, pricePrecision_)
            << "   │   "
            << right << setw(24)
            << formatVolume(volume);
        return row.str();
    }

    double roundToTick(double price) const {
        if (tickSize_ <= 0.0) {
            return price;
        }
        return round(price / tickSize_) * tickSize_;
    }

    long randomVolume() {
        const long minLots = minVolume_ / volumeStep_;
        const long maxLots = maxVolume_ / volumeStep_;
        uniform_int_distribution<long> volume(minLots, maxLots);
        return volume(rng_) * volumeStep_;
    }

    long clampVolume(long volume) const {
        if (volume < minVolume_) {
            return minVolume_;
        }
        if (volume > maxVolume_) {
            return maxVolume_;
        }
        return volume;
    }

    string symbol_;
    vector<OrderBookLevel> bids_;
    vector<OrderBookLevel> offers_;
    double midPrice_;
    double anchorPrice_;
    double tickSize_;
    double spread_;
    int depth_;
    int pricePrecision_;
    long minVolume_;
    long maxVolume_;
    long volumeStep_;
    mt19937 rng_;
};

// ============================================================
// Независимый поток котировок внешнего поставщика ликвидности
// (External LP) по паре CNY/RUB
// ============================================================
struct ExternalQuote {
    double bid;
    double ask;
    long bidSize;
    long askSize;

    ExternalQuote()
        : bid(0.0), ask(0.0), bidSize(0), askSize(0) {}
};

class ExternalLiquidityProvider {
public:
    ExternalLiquidityProvider(double midPrice,
                              double tickSize,
                              double spread,
                              long minSize,
                              long maxSize,
                              unsigned int seed)
        : midPrice_(midPrice),
          anchorPrice_(midPrice),
          tickSize_(tickSize),
          spread_(spread),
          minSize_(minSize),
          maxSize_(maxSize),
          rng_(seed),
          manualMode_(false),
          running_(false) {
        recalculate();
    }

    ~ExternalLiquidityProvider() {
        stop();
    }

    void start() {
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true)) {
            return;
        }

        worker_ = thread([this]() {
            while (running_) {
                update();
                sleepWhileRunning(running_, SIM_LP_TICK_MS);
            }
        });
    }

    void stop() {
        running_ = false;
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    ExternalQuote getQuote() const {
        lock_guard<mutex> lock(quoteMutex_);
        return quote_;
    }

    // Ручной курс LP: котировка фиксируется и перестаёт случайно гулять.
    void setManualRate(double rate) {
        lock_guard<mutex> lock(quoteMutex_);
        manualMode_ = true;
        midPrice_ = roundToTick(rate);
        anchorPrice_ = midPrice_;
        recalculateLocked();
    }

    // Возврат к автоматической генерации курса от текущего значения.
    void enableAutoMode() {
        lock_guard<mutex> lock(quoteMutex_);
        manualMode_ = false;
        anchorPrice_ = midPrice_;
    }

    bool isManualMode() const {
        lock_guard<mutex> lock(quoteMutex_);
        return manualMode_;
    }

private:
    void update() {
        lock_guard<mutex> lock(quoteMutex_);

        // В ручном режиме курс зафиксирован до возврата в авторежим.
        if (manualMode_) {
            return;
        }

        uniform_real_distribution<double> priceStep(-2.0, 2.0);
        const double meanReversion = (anchorPrice_ - midPrice_) * 0.03;
        midPrice_ = roundToTick(midPrice_ + priceStep(rng_) * tickSize_ + meanReversion);

        const double minMid = anchorPrice_ * 0.95;
        const double maxMid = anchorPrice_ * 1.05;
        if (midPrice_ < minMid) {
            midPrice_ = minMid;
        }
        if (midPrice_ > maxMid) {
            midPrice_ = maxMid;
        }

        recalculateLocked();
    }

    void recalculate() {
        lock_guard<mutex> lock(quoteMutex_);
        recalculateLocked();
    }

    void recalculateLocked() {
        quote_.bid = roundToTick(midPrice_ - spread_ / 2.0);
        quote_.ask = roundToTick(midPrice_ + spread_ / 2.0);
        quote_.bidSize = randomSize();
        quote_.askSize = randomSize();
    }

    double roundToTick(double price) const {
        if (tickSize_ <= 0.0) {
            return price;
        }
        return round(price / tickSize_) * tickSize_;
    }

    long randomSize() {
        uniform_int_distribution<long> size(minSize_, maxSize_);
        return size(rng_);
    }

    double midPrice_;
    double anchorPrice_;
    double tickSize_;
    double spread_;
    long minSize_;
    long maxSize_;
    mt19937 rng_;
    ExternalQuote quote_;
    bool manualMode_;

    mutable mutex quoteMutex_;
    atomic<bool> running_;
    thread worker_;
};

// ============================================================
// Класс симулятора биржи
// ============================================================
class Simulator : public FIX::Application {
public:
    Simulator()
        : cnyByn_("CNY/BYN", 0.45500, 0.0001, 0.0050,
                  BOOK_DEPTH, 100000, 2000000, 1000, 4, 1001),
          rubByn_("RUB/BYN", 0.03650, 0.00001, 0.00004,
                  BOOK_DEPTH, 1000000, 20000000, 10000, 5, 2002),
          externalLp_(12.2000, 0.001, 0.008, 100000, 2000000, 3003),
          running_(false),
          execCounter_(0),
          inputActive_(false) {}

    ~Simulator() override {
        stop();
    }

    void start() {
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true)) {
            return;
        }

        marketThread_ = thread(&Simulator::marketDataLoop, this);
        externalLp_.start();
    }

    void stop() {
        running_ = false;

        if (marketThread_.joinable()) {
            marketThread_.join();
        }

        externalLp_.stop();
    }

    // ============================================================
    // Ручной ввод курса внешнего LP (CNY/RUB).
    // Пока идёт ввод, рыночный поток не перерисовывает экран,
    // иначе приглашение и введённое значение будут затёрты.
    // ============================================================
    void promptLpRate() {
        bool expected = false;
        if (!inputActive_.compare_exchange_strong(expected, true)) {
            return;
        }

        {
            lock_guard<mutex> lock(outputMutex_);
            const ExternalQuote quote = externalLp_.getQuote();
            cout << CLEAR_SCREEN
                 << "============================================================\n"
                 << " Ввод курса внешнего LP (CNY/RUB)\n"
                 << "============================================================\n"
                 << " Текущий Bid: " << fixed << setprecision(4) << quote.bid
                 << " | Ask: " << quote.ask << '\n'
                 << " Режим: "
                 << (externalLp_.isManualMode() ? "ручной" : "автоматический")
                 << "\n\n"
                 << " Введите курс (например 12.2000).\n"
                 << " 0 — вернуть авторежим, пустая строка — отмена.\n"
                 << flush;
        }

        bool applied = false;
        string line;

        while (!g_stopRequested) {
            {
                lock_guard<mutex> lock(outputMutex_);
                cout << " Курс: " << flush;
            }

            if (!readLineFromStdin(line)) {
                break;
            }

            line = trim(line);
            if (line.empty()) {
                break;
            }

            istringstream parser(line);
            double rate = 0.0;
            char extra = 0;

            if ((parser >> rate) && !(parser >> extra) &&
                rate >= 0.0 && rate <= 1000.0) {
                if (rate == 0.0) {
                    externalLp_.enableAutoMode();
                } else {
                    externalLp_.setManualRate(rate);
                }
                applied = true;
                break;
            }

            {
                lock_guard<mutex> lock(outputMutex_);
                cout << " Некорректный курс. Нужно число от 0 до 1000.\n";
            }
        }

        if (applied) {
            lock_guard<mutex> lock(outputMutex_);
            const ExternalQuote quote = externalLp_.getQuote();
            cout << " Курс LP применён. Bid: " << fixed << setprecision(4)
                 << quote.bid << " | Ask: " << quote.ask << '\n';
        }

        inputActive_ = false;
        renderConsole();
    }

    // ============================================================
    // Колбэки FIX::Application
    // ============================================================
    void onCreate(const FIX::SessionID&) override {}

    void onLogon(const FIX::SessionID& sessionID) override {
        lock_guard<mutex> lock(subscriptionsMutex_);
        activeSessions_[sessionID.toString()] = sessionID;
    }

    void onLogout(const FIX::SessionID& sessionID) override {
        {
            lock_guard<mutex> lock(subscriptionsMutex_);
            activeSessions_.erase(sessionID.toString());
            subscriptions_.erase(sessionID.toString());
        }

        // Клиент отключился: его активные заявки больше не могут быть
        // исполнены и не должны оставаться в стакане.
        const chrono::steady_clock::time_point now =
            chrono::steady_clock::now();
        lock_guard<mutex> lock(ordersMutex_);
        for (map<string, ActiveOrder>::iterator it = activeOrders_.begin();
             it != activeOrders_.end(); ++it) {
            if (it->second.state == ActiveOrder::ACTIVE &&
                it->second.sessionID == sessionID) {
                it->second.state = ActiveOrder::CANCELED;
                it->second.updated = now;
            }
        }
    }

    void fromApp(const FIX::Message& message, const FIX::SessionID& sessionID)
        throw(FIX::FieldNotFound, FIX::IncorrectDataFormat,
              FIX::IncorrectTagValue, FIX::UnsupportedMessageType) override {

        FIX::MsgType msgType;
        message.getHeader().getField(msgType);
        const string type = msgType.getString();

        // === АГРЕССИВНОЕ ЛОГИРОВАНИЕ ===
        // MarketDataRequest (V) приходит только при подписке, поэтому
        // логируем все входящие прикладные сообщения.
        std::cerr << "[SIM] Получено сообщение MsgType=" << type << std::endl;

        if (type == "V") {
            handleMarketDataRequest(message, sessionID);
        } else if (type == "D") {
            handleNewOrder(message, sessionID);
        } else if (type == "F") {
            handleOrderCancelRequest(message, sessionID);
        } else {
            std::cerr << "[SIM] Неподдерживаемый тип сообщения: " << type << std::endl;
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
    struct ActiveOrder {
        enum State {
            ACTIVE,
            FILLED,
            CANCELED,
            REJECTED
        };

        FIX::ClOrdID clOrdID;
        FIX::Symbol symbol;
        FIX::Side side;
        FIX::OrderQty qty;
        FIX::Price price;
        FIX::OrdType ordType;
        FIX::SessionID sessionID;
        State state;
        chrono::steady_clock::time_point updated;

        ActiveOrder()
            : ordType(FIX::OrdType_LIMIT),
              state(ACTIVE),
              updated(chrono::steady_clock::now()) {}
    };

    struct Subscription {
        FIX::SessionID sessionID;
        string symbol;
        string mdReqID;
        int marketDepth;
        bool updates;

        Subscription()
            : marketDepth(0), updates(false) {}
    };

    static bool isSupportedSymbol(const string& symbol) {
        return symbol == "CNY/BYN" ||
               symbol == "RUB/BYN" ||
               symbol == "CNY/RUB";
    }

    // Лучшая встречная цена: ask для покупки, bid для продажи.
    // Возвращает false, если рыночных данных по инструменту нет.
    bool getBestCounterPrice(const string& symbol, bool buy, double& price) {
        if (symbol == "CNY/RUB") {
            const ExternalQuote quote = externalLp_.getQuote();
            price = buy ? quote.ask : quote.bid;
            return price > 0.0;
        }

        if (symbol != "CNY/BYN" && symbol != "RUB/BYN") {
            return false;
        }

        lock_guard<mutex> lock(marketDataMutex_);
        const OrderBook& book = (symbol == "CNY/BYN") ? cnyByn_ : rubByn_;
        price = buy ? book.getBestOffer() : book.getBestBid();
        return price > 0.0;
    }

    // Проверяет, может ли заявка исполниться по текущей встречной цене.
    // Лимитная заявка исполняется только если её цена пересекает рынок:
    //   BUY  — лимит не ниже лучшего ask;
    //   SELL — лимит не выше лучшего bid.
    // Исполнение идёт по лучшей встречной цене, а не по цене лимита.
    static bool isMarketable(const ActiveOrder& order, double counterPrice,
                             double& execPrice) {
        if (order.ordType == FIX::OrdType_MARKET) {
            execPrice = counterPrice;
            return true;
        }
        if (order.ordType != FIX::OrdType_LIMIT) {
            return false;
        }

        const double limitPrice = order.price.getValue();
        if (limitPrice <= 0.0) {
            return false;
        }

        if (order.side == FIX::Side_BUY) {
            if (limitPrice < counterPrice) {
                return false;
            }
        } else if (order.side == FIX::Side_SELL) {
            if (limitPrice > counterPrice) {
                return false;
            }
        } else {
            return false;
        }

        execPrice = counterPrice;
        return true;
    }

    // ============================================================
    // Обработка MarketDataRequest для CNY/BYN, RUB/BYN и CNY/RUB
    // ============================================================
    void handleMarketDataRequest(const FIX::Message& msg, const FIX::SessionID& sid) {
        if (!msg.isSetField(FIX::FIELD::MDReqID) ||
            !msg.isSetField(FIX::FIELD::SubscriptionRequestType)) {
            return;
        }

        FIX::MDReqID reqId;
        msg.getField(reqId);

        FIX::SubscriptionRequestType subscriptionType;
        msg.getField(subscriptionType);

        int marketDepth = 0;
        if (msg.isSetField(FIX::FIELD::MarketDepth)) {
            FIX::MarketDepth depth;
            msg.getField(depth);
            marketDepth = depth.getValue();
        }

        vector<string> symbols;
        if (msg.isSetField(FIX::FIELD::NoRelatedSym)) {
            FIX::NoRelatedSym noRelatedSym;
            msg.getField(noRelatedSym);

            for (int i = 1; i <= noRelatedSym.getValue(); ++i) {
                FIX44::MarketDataRequest::NoRelatedSym group;
                msg.getGroup(i, group);

                if (group.isSetField(FIX::FIELD::Symbol)) {
                    FIX::Symbol symbol;
                    group.getField(symbol);
                    symbols.push_back(symbol.getString());
                }
            }
        }

        if (symbols.empty()) {
            return;
        }

        const bool unsubscribe =
            (subscriptionType == FIX::SubscriptionRequestType_DISABLE_PREVIOUS_SNAPSHOT_PLUS_UPDATE_REQUEST);
        const bool updates =
            (subscriptionType == FIX::SubscriptionRequestType_SNAPSHOT_PLUS_UPDATES);
        const bool snapshotOnly =
            (subscriptionType == FIX::SubscriptionRequestType_SNAPSHOT);

        if (!unsubscribe && !updates && !snapshotOnly) {
            sendMarketDataReject(sid, reqId.getString(),
                                 FIX::MDReqRejReason_UNSUPPORTED_SUBSCRIPTIONREQUESTTYPE,
                                 "Unsupported subscription request type");
            return;
        }

        // Если запрошен неизвестный инструмент — отклоняем весь запрос.
        for (size_t i = 0; i < symbols.size(); ++i) {
            if (!isSupportedSymbol(symbols[i])) {
                sendMarketDataReject(sid, reqId.getString(),
                                     FIX::MDReqRejReason_UNKNOWN_SYMBOL,
                                     "Unknown symbol: " + symbols[i]);
                return;
            }
        }

        {
            lock_guard<mutex> lock(subscriptionsMutex_);
            map<string, Subscription>& sessionSubscriptions =
                subscriptions_[sid.toString()];

            for (size_t i = 0; i < symbols.size(); ++i) {
                const string& symbol = symbols[i];

                if (unsubscribe) {
                    sessionSubscriptions.erase(symbol);
                } else if (updates) {
                    Subscription subscription;
                    subscription.sessionID = sid;
                    subscription.symbol = symbol;
                    subscription.mdReqID = reqId.getString();
                    subscription.marketDepth = marketDepth;
                    subscription.updates = true;
                    sessionSubscriptions[symbol] = subscription;
                }
            }
        }

        if (snapshotOnly || updates) {
            for (size_t i = 0; i < symbols.size(); ++i) {
                sendSnapshot(sid, symbols[i], reqId.getString(), marketDepth);
            }
        }
    }

    void sendMarketDataReject(const FIX::SessionID& sid,
                              const string& mdReqID,
                              char reason,
                              const string& text) {
        try {
            FIX44::MarketDataRequestReject reject{FIX::MDReqID(mdReqID)};
            reject.set(FIX::MDReqRejReason(reason));
            reject.set(FIX::Text(text));
            FIX::Session::sendToTarget(reject, sid);
        } catch (...) {
            // Silent mode: ошибки не выводятся в консоль.
        }
    }

    void sendSnapshot(const FIX::SessionID& sid,
                      const string& symbol,
                      const string& mdReqID,
                      int marketDepth) {
        vector<OrderBookLevel> bids;
        vector<OrderBookLevel> offers;
        ExternalQuote externalQuote;

        if (symbol == "CNY/BYN" || symbol == "RUB/BYN") {
            lock_guard<mutex> lock(marketDataMutex_);
            const OrderBook& book = (symbol == "CNY/BYN") ? cnyByn_ : rubByn_;
            bids = book.getBids();
            offers = book.getOffers();
        } else if (symbol == "CNY/RUB") {
            externalQuote = externalLp_.getQuote();
        } else {
            return;
        }

        try {
            FIX44::MarketDataSnapshotFullRefresh snapshot;
            snapshot.set(FIX::MDReqID(mdReqID));
            snapshot.set(FIX::Symbol(symbol));

            if (symbol == "CNY/RUB") {
                FIX44::MarketDataSnapshotFullRefresh::NoMDEntries bidEntry;
                bidEntry.set(FIX::MDEntryType(FIX::MDEntryType_BID));
                bidEntry.set(FIX::MDEntryPx(externalQuote.bid));
                bidEntry.set(FIX::MDEntrySize(static_cast<double>(externalQuote.bidSize)));
                snapshot.addGroup(bidEntry);

                FIX44::MarketDataSnapshotFullRefresh::NoMDEntries askEntry;
                askEntry.set(FIX::MDEntryType(FIX::MDEntryType_OFFER));
                askEntry.set(FIX::MDEntryPx(externalQuote.ask));
                askEntry.set(FIX::MDEntrySize(static_cast<double>(externalQuote.askSize)));
                snapshot.addGroup(askEntry);
            } else {
                size_t bidLevels = bids.size();
                size_t offerLevels = offers.size();

                if (marketDepth > 0) {
                    const size_t requestedDepth = static_cast<size_t>(marketDepth);
                    bidLevels = min(bidLevels, requestedDepth);
                    offerLevels = min(offerLevels, requestedDepth);
                }

                for (size_t i = 0; i < bidLevels; ++i) {
                    FIX44::MarketDataSnapshotFullRefresh::NoMDEntries entry;
                    entry.set(FIX::MDEntryType(FIX::MDEntryType_BID));
                    entry.set(FIX::MDEntryPx(bids[i].price));
                    entry.set(FIX::MDEntrySize(static_cast<double>(bids[i].volume)));
                    snapshot.addGroup(entry);
                }

                for (size_t i = 0; i < offerLevels; ++i) {
                    FIX44::MarketDataSnapshotFullRefresh::NoMDEntries entry;
                    entry.set(FIX::MDEntryType(FIX::MDEntryType_OFFER));
                    entry.set(FIX::MDEntryPx(offers[i].price));
                    entry.set(FIX::MDEntrySize(static_cast<double>(offers[i].volume)));
                    snapshot.addGroup(entry);
                }
            }

            FIX::Session::sendToTarget(snapshot, sid);
        } catch (...) {
            // Silent mode: ошибки не выводятся в консоль.
        }
    }

    void sendPeriodicSnapshots() {
        vector<Subscription> subscriptions;

        {
            lock_guard<mutex> lock(subscriptionsMutex_);
            for (map<string, map<string, Subscription> >::const_iterator sessionIt =
                     subscriptions_.begin();
                 sessionIt != subscriptions_.end(); ++sessionIt) {
                for (map<string, Subscription>::const_iterator symbolIt =
                         sessionIt->second.begin();
                     symbolIt != sessionIt->second.end(); ++symbolIt) {
                    if (symbolIt->second.updates) {
                        subscriptions.push_back(symbolIt->second);
                    }
                }
            }
        }

        for (size_t i = 0; i < subscriptions.size(); ++i) {
            const Subscription& subscription = subscriptions[i];
            sendSnapshot(subscription.sessionID,
                         subscription.symbol,
                         subscription.mdReqID,
                         subscription.marketDepth);
        }
    }

    // ============================================================
    // Центральный цикл симулятора.
    // Скорость работы (пересчёт стаканов и рассылка FIX) и скорость
    // обновления экрана задаются независимыми таймерами, поэтому
    // экран можно перерисовывать чаще, чем меняется рынок.
    // ============================================================
    void marketDataLoop() {
        chrono::steady_clock::time_point nextMarketTick =
            chrono::steady_clock::now();
        chrono::steady_clock::time_point nextRender = nextMarketTick;

        while (running_) {
            const chrono::steady_clock::time_point now =
                chrono::steady_clock::now();

            // Скорость работы: пересчёт стаканов и рассылка снимков.
            if (now >= nextMarketTick) {
                {
                    lock_guard<mutex> lock(marketDataMutex_);
                    cnyByn_.update();
                    rubByn_.update();
                }

                // После сдвига рынка проверяем, не пересекли ли
                // стоящие в стакане лимитные заявки.
                matchRestingOrders();

                sendPeriodicSnapshots();
                nextMarketTick =
                    nextDeadline(nextMarketTick, now, SIM_MARKET_TICK_MS);
            }

            // Скорость обновления экрана.
            if (now >= nextRender) {
                renderConsole();
                nextRender =
                    nextDeadline(nextRender, now, SIM_RENDER_INTERVAL_MS);
            }

            const chrono::steady_clock::time_point nextWake =
                (nextMarketTick < nextRender) ? nextMarketTick : nextRender;

            long long waitMs = chrono::duration_cast<chrono::milliseconds>(
                nextWake - chrono::steady_clock::now()).count();
            if (waitMs < 0) {
                waitMs = 0;
            }

            sleepWhileRunning(running_, static_cast<int>(waitMs));
        }
    }

    // Единственное место, где разрешён вывод в терминал.
    // Сначала формируется весь кадр, затем экран очищается и кадр выводится.
    void renderConsole() {
        if (inputActive_.load()) {
            return;
        }

        const vector<BotOrderDisplay> cnyOrders = botOrdersForSymbol("CNY/BYN");
        const vector<BotOrderDisplay> rubOrders = botOrdersForSymbol("RUB/BYN");

        ostringstream frame;

        {
            lock_guard<mutex> lock(marketDataMutex_);
            cnyByn_.display(frame, cnyOrders);
            rubByn_.display(frame, rubOrders);
        }

        const ExternalQuote quote = externalLp_.getQuote();
        const bool manualLp = externalLp_.isManualMode();

        frame << "[EXT LP] CNY/RUB | Bid: "
              << fixed << setprecision(4) << quote.bid
              << " | Ask: " << quote.ask
              << " | режим: " << (manualLp ? "РУЧНОЙ" : "АВТО")
              << '\n';
        frame << "[q] Выход   [l] Ввести курс LP (CNY/RUB)"
              << "   |   рынок: " << SIM_MARKET_TICK_MS << " мс"
              << ", экран: " << SIM_RENDER_INTERVAL_MS << " мс"
              << '\n';

        lock_guard<mutex> lock(outputMutex_);
        if (inputActive_.load()) {
            return;
        }
        cout << CLEAR_SCREEN << frame.str() << flush;
    }

    // ============================================================
    // Заявки бота для отображения в стакане.
    // Исполненные/отменённые заявки остаются видимыми ещё несколько
    // секунд, чтобы их можно было увидеть между обновлениями экрана.
    // ============================================================
    vector<BotOrderDisplay> botOrdersForSymbol(const string& symbol) {
        vector<BotOrderDisplay> result;
        const chrono::steady_clock::time_point now = chrono::steady_clock::now();

        lock_guard<mutex> lock(ordersMutex_);

        map<string, ActiveOrder>::iterator it = activeOrders_.begin();
        while (it != activeOrders_.end()) {
            const bool expired =
                (it->second.state != ActiveOrder::ACTIVE) &&
                (now - it->second.updated >
                 chrono::milliseconds(SIM_ORDER_RETENTION_MS));

            if (expired) {
                it = activeOrders_.erase(it);
                continue;
            }

            if (it->second.symbol.getString() == symbol) {
                BotOrderDisplay display;
                display.buy = (it->second.side == FIX::Side_BUY);
                display.price = it->second.price.getValue();
                display.quantity = static_cast<long>(it->second.qty.getValue());
                display.active = (it->second.state == ActiveOrder::ACTIVE);
                result.push_back(display);
            }

            ++it;
        }

        return result;
    }

    // ============================================================
    // Обработка новых заявок
    // ============================================================
    void handleNewOrder(const FIX::Message& msg, const FIX::SessionID& sid) {
        FIX::ClOrdID clOrdId;
        FIX::Symbol symbol;
        FIX::Side side;
        FIX::OrderQty qty;

        msg.getField(clOrdId);
        msg.getField(symbol);
        msg.getField(side);
        msg.getField(qty);

        FIX::OrdType ordType(FIX::OrdType_LIMIT);
        if (msg.isSetField(FIX::FIELD::OrdType)) {
            msg.getField(ordType);
        }

        FIX::Price price(0.0);
        if (msg.isSetField(FIX::FIELD::Price)) {
            msg.getField(price);
        }

        if (ordType != FIX::OrdType_LIMIT &&
            ordType != FIX::OrdType_MARKET) {
            sendExecutionReject(clOrdId, symbol, side, qty, sid,
                                "Unsupported order type");
            renderConsole();
            return;
        }

        // Лимитная заявка без цены не может стоять в стакане.
        if (ordType == FIX::OrdType_LIMIT && price.getValue() <= 0.0) {
            sendExecutionReject(clOrdId, symbol, side, qty, sid,
                                "Limit price is required");
            renderConsole();
            return;
        }

        const string orderId = clOrdId.getString();

        ActiveOrder order;
        order.clOrdID = clOrdId;
        order.symbol = symbol;
        order.side = side;
        order.qty = qty;
        order.price = price;
        order.ordType = ordType;
        order.sessionID = sid;
        order.state = ActiveOrder::ACTIVE;
        order.updated = chrono::steady_clock::now();

        {
            lock_guard<mutex> lock(ordersMutex_);
            activeOrders_[orderId] = order;
        }

        // Сразу показываем заявку в стакане (активная — ярко-зелёная).
        renderConsole();

        this_thread::sleep_for(chrono::milliseconds(SIM_ORDER_EXEC_DELAY_MS));

        // Заявку могли отменить или исполнить, пока мы ждали.
        ActiveOrder current;
        {
            lock_guard<mutex> lock(ordersMutex_);
            map<string, ActiveOrder>::iterator it = activeOrders_.find(orderId);
            if (it == activeOrders_.end() ||
                it->second.state != ActiveOrder::ACTIVE) {
                return;
            }
            current = it->second;
        }

        double counterPrice = 0.0;
        if (!getBestCounterPrice(current.symbol.getString(),
                                 current.side == FIX::Side_BUY,
                                 counterPrice)) {
            {
                lock_guard<mutex> lock(ordersMutex_);
                map<string, ActiveOrder>::iterator it = activeOrders_.find(orderId);
                if (it != activeOrders_.end() &&
                    it->second.state == ActiveOrder::ACTIVE) {
                    it->second.state = ActiveOrder::REJECTED;
                    it->second.updated = chrono::steady_clock::now();
                } else {
                    return;
                }
            }

            sendExecutionReject(clOrdId, symbol, side, qty, sid,
                                "No market data for symbol");
            renderConsole();
            return;
        }

        double execPrice = 0.0;
        if (!isMarketable(current, counterPrice, execPrice)) {
            // Лимитная заявка не пересекает рынок — оставляем её
            // активной в стакане до изменения цен.
            return;
        }

        // Фиксируем исполнение до отправки отчёта: запоздавшая отмена
        // уже не сможет перевести заявку в состояние CANCELED.
        {
            lock_guard<mutex> lock(ordersMutex_);
            map<string, ActiveOrder>::iterator it = activeOrders_.find(orderId);
            if (it == activeOrders_.end() ||
                it->second.state != ActiveOrder::ACTIVE) {
                return;
            }
            it->second.state = ActiveOrder::FILLED;
            it->second.updated = chrono::steady_clock::now();
        }

        sendExecutionReport(clOrdId, symbol, side, qty, execPrice, sid);
        renderConsole();
    }

    // ============================================================
    // Исполнение лимитных заявок, стоящих в стакане.
    // Вызывается после каждого обновления рынка. Заявка исполняется
    // только когда встречная цена пересекает её лимит.
    // ============================================================
    void matchRestingOrders() {
        vector<ActiveOrder> restingOrders;

        {
            lock_guard<mutex> lock(ordersMutex_);
            for (map<string, ActiveOrder>::const_iterator it =
                     activeOrders_.begin();
                 it != activeOrders_.end(); ++it) {
                if (it->second.state == ActiveOrder::ACTIVE &&
                    it->second.ordType == FIX::OrdType_LIMIT) {
                    restingOrders.push_back(it->second);
                }
            }
        }

        vector<pair<ActiveOrder, double> > fills;

        for (size_t i = 0; i < restingOrders.size(); ++i) {
            double counterPrice = 0.0;
            if (!getBestCounterPrice(restingOrders[i].symbol.getString(),
                                     restingOrders[i].side == FIX::Side_BUY,
                                     counterPrice)) {
                continue;
            }

            double execPrice = 0.0;
            if (!isMarketable(restingOrders[i], counterPrice, execPrice)) {
                continue;
            }

            ActiveOrder filled;
            bool marked = false;

            {
                lock_guard<mutex> lock(ordersMutex_);
                map<string, ActiveOrder>::iterator it =
                    activeOrders_.find(
                        restingOrders[i].clOrdID.getString());
                if (it != activeOrders_.end() &&
                    it->second.state == ActiveOrder::ACTIVE) {
                    it->second.state = ActiveOrder::FILLED;
                    it->second.updated = chrono::steady_clock::now();
                    filled = it->second;
                    marked = true;
                }
            }

            if (marked) {
                fills.push_back(make_pair(filled, execPrice));
            }
        }

        for (size_t i = 0; i < fills.size(); ++i) {
            const ActiveOrder& order = fills[i].first;
            sendExecutionReport(order.clOrdID, order.symbol, order.side,
                                order.qty, fills[i].second,
                                order.sessionID);
        }

        if (!fills.empty()) {
            renderConsole();
        }
    }

    // ============================================================
    // Обработка запроса отмены.
    // Поиск строго по OrigClOrdID, как требует FIX-логика отмены.
    // ============================================================
    void handleOrderCancelRequest(const FIX::Message& msg, const FIX::SessionID& sid) {
        FIX::OrigClOrdID origClOrdId;
        FIX::ClOrdID clOrdId;
        FIX::Symbol symbol;
        FIX::Side side;

        // Если каких-то полей нет, перехватываем исключение, чтобы не ронять сессию
        try {
            msg.getField(origClOrdId);
            msg.getField(clOrdId);
            msg.getField(symbol);
            msg.getField(side);
        } catch (const std::exception& e) {
            std::cerr << "[SIM] OrderCancelRequest без обязательных полей: "
                      << e.what() << std::endl;
            return;
        }

        const string origId = origClOrdId.getString();
        const string cancelId = clOrdId.getString();

        std::cerr << "[SIM] Получение OrderCancelRequest:"
                  << " OrigClOrdID(41)=" << origId
                  << " ClOrdID(11)=" << cancelId
                  << " Symbol=" << symbol.getString()
                  << " Side=" << side.getString() << std::endl;

        ActiveOrder order;
        bool found = false;
        string failReason;

        {
            lock_guard<mutex> lock(ordersMutex_);
            std::cerr << "[SIM] Попытка найти ордер в activeOrders_ по OrigClOrdID="
                      << origId << std::endl;

            map<string, ActiveOrder>::iterator it = activeOrders_.find(origId);
            if (it == activeOrders_.end()) {
                failReason = "ордер с таким OrigClOrdID отсутствует";
            } else if (it->second.state != ActiveOrder::ACTIVE) {
                failReason = "ордер найден, но состояние уже " + stateName(it->second.state);
            } else {
                order = it->second;
                it->second.state = ActiveOrder::CANCELED;
                it->second.updated = chrono::steady_clock::now();
                found = true;
            }
        }

        if (found) {
            std::cerr << "[SIM] Результат поиска: НАЙДЕН, состояние -> CANCELED."
                      << " Отправляем ExecutionReport (ExecType=4, OrdStatus=4)"
                      << " ClOrdID=" << cancelId
                      << " OrigClOrdID=" << origId << std::endl;

            try {
                FIX44::ExecutionReport report;
                report.set(FIX::OrderID("ORD_" + origId));
                // ClOrdID — идентификатор самого запроса на отмену.
                report.set(FIX::ClOrdID(cancelId));
                // OrigClOrdID — идентификатор исходного ордера.
                report.set(FIX::OrigClOrdID(origId));
                report.set(FIX::ExecID("CXL_EXEC_" + to_string(++execCounter_)));
                // FIX 4.4: ExecType=CANCELED ('4') и OrdStatus=CANCELED ('4').
                report.set(FIX::ExecType(FIX::ExecType_CANCELED));
                report.set(FIX::OrdStatus(FIX::OrdStatus_CANCELED));
                report.set(order.symbol);
                report.set(order.side);
                report.set(order.qty);
                report.set(FIX::LeavesQty(0));
                report.set(FIX::CumQty(0));
                report.set(FIX::AvgPx(0.0));

                FIX::Session::sendToTarget(report, sid);

                std::cerr << "[SIM] ExecutionReport отправлен: ClOrdID=" << cancelId
                          << " OrigClOrdID=" << origId
                          << " ExecType=4 OrdStatus=4" << std::endl;
            } catch (const std::exception& e) {
                std::cerr << "[SIM] ОШИБКА отправки ExecutionReport: "
                          << e.what() << std::endl;
            } catch (...) {
                std::cerr << "[SIM] ОШИБКА отправки ExecutionReport: неизвестное исключение"
                          << std::endl;
            }
        } else {
            std::cerr << "[SIM] Результат поиска: НЕ НАЙДЕН (" << failReason
                      << "). Отправляем OrderCancelReject (CxlRejReason=1)"
                      << " ClOrdID=" << cancelId
                      << " OrigClOrdID=" << origId << std::endl;

            try {
                FIX44::OrderCancelReject reject(
                    FIX::OrderID("NONE"),
                    clOrdId,
                    origClOrdId,
                    FIX::OrdStatus(FIX::OrdStatus_REJECTED),
                    FIX::CxlRejResponseTo(FIX::CxlRejResponseTo_ORDER_CANCEL_REQUEST));

                reject.set(FIX::CxlRejReason(FIX::CxlRejReason_UNKNOWN_ORDER));
                reject.set(FIX::Text("Order not found or already filled"));

                FIX::Session::sendToTarget(reject, sid);

                std::cerr << "[SIM] OrderCancelReject отправлен: ClOrdID=" << cancelId
                          << " OrigClOrdID=" << origId << std::endl;
            } catch (const std::exception& e) {
                std::cerr << "[SIM] ОШИБКА отправки OrderCancelReject: "
                          << e.what() << std::endl;
            } catch (...) {
                std::cerr << "[SIM] ОШИБКА отправки OrderCancelReject: неизвестное исключение"
                          << std::endl;
            }
        }

        renderConsole();
    }

    static string stateName(ActiveOrder::State state) {
        switch (state) {
            case ActiveOrder::ACTIVE:   return "ACTIVE";
            case ActiveOrder::FILLED:   return "FILLED";
            case ActiveOrder::CANCELED: return "CANCELED";
            case ActiveOrder::REJECTED: return "REJECTED";
            default:                    return "UNKNOWN";
        }
    }

    // ============================================================
    // Отправка отчёта об исполнении
    // ============================================================
    void sendExecutionReport(const FIX::ClOrdID& clOrdId,
                             const FIX::Symbol& symbol,
                             const FIX::Side& side,
                             const FIX::OrderQty& qty,
                             double execPrice,
                             const FIX::SessionID& sid) {
        try {
            const string execId = "EXEC_" + to_string(++execCounter_);

            FIX44::ExecutionReport report;
            report.set(FIX::OrderID("ORD_" + execId));
            report.set(clOrdId);
            report.set(FIX::ExecID(execId));
            // В FIX 4.4 исполнение обозначается ExecType=TRADE ('F'),
            // а OrdStatus=FILLED ('2').
            report.set(FIX::ExecType(FIX::ExecType_TRADE));
            report.set(FIX::OrdStatus(FIX::OrdStatus_FILLED));
            report.set(symbol);
            report.set(side);
            report.set(qty);
            report.set(FIX::LeavesQty(0));
            report.set(FIX::CumQty(qty));
            report.set(FIX::AvgPx(execPrice));
            report.set(FIX::LastQty(qty));
            report.set(FIX::LastPx(execPrice));

            FIX::Session::sendToTarget(report, sid);
        } catch (...) {
            // Silent mode: ошибки не выводятся в консоль.
        }
    }

    void sendExecutionReject(const FIX::ClOrdID& clOrdId,
                             const FIX::Symbol& symbol,
                             const FIX::Side& side,
                             const FIX::OrderQty& qty,
                             const FIX::SessionID& sid,
                             const string& text) {
        try {
            const string execId = "REJ_" + to_string(++execCounter_);

            FIX44::ExecutionReport report;
            report.set(FIX::OrderID("ORD_" + execId));
            report.set(clOrdId);
            report.set(FIX::ExecID(execId));
            report.set(FIX::ExecType(FIX::ExecType_REJECTED));
            report.set(FIX::OrdStatus(FIX::OrdStatus_REJECTED));
            report.set(symbol);
            report.set(side);
            report.set(qty);
            report.set(FIX::LeavesQty(0));
            report.set(FIX::CumQty(0));
            report.set(FIX::AvgPx(0.0));
            report.set(FIX::Text(text));

            FIX::Session::sendToTarget(report, sid);
        } catch (...) {
            // Silent mode: ошибки не выводятся в консоль.
        }
    }

    // Два основных биржевых стакана
    OrderBook cnyByn_;
    OrderBook rubByn_;

    // Независимый поток внешнего поставщика ликвидности
    ExternalLiquidityProvider externalLp_;

    atomic<bool> running_;
    atomic<int> execCounter_;
    atomic<bool> inputActive_;
    thread marketThread_;

    mutex marketDataMutex_;
    mutex subscriptionsMutex_;
    mutex ordersMutex_;
    mutex outputMutex_;

    map<string, FIX::SessionID> activeSessions_;
    map<string, map<string, Subscription> > subscriptions_;
    map<string, ActiveOrder> activeOrders_;
};

// ============================================================
// Точка входа
// ============================================================
int main() {
    std::signal(SIGINT, handleStopSignal);
    std::signal(SIGTERM, handleStopSignal);

    try {
        FIX::SessionSettings settings("config/acceptor.cfg");
        Simulator application;
        FIX::FileStoreFactory storeFactory("data");
        FIX::FileLogFactory logFactory("log");
        FIX::SocketAcceptor acceptor(application, storeFactory, settings, logFactory);

        acceptor.start();
        application.start();

        // Одиночные клавиши (q, l) должны читаться без Enter.
        TerminalRawMode terminalMode;
        bool keyboardEnabled = true;

        while (!g_stopRequested) {
            if (keyboardEnabled && kbhit()) {
                const int ch = getch();

                if (ch == EOF) {
                    // stdin закрыт (например, запуск без терминала) —
                    // отключаем клавиатуру, чтобы не крутиться в цикле.
                    keyboardEnabled = false;
                } else if (ch == 'q' || ch == 'Q') {
                    g_stopRequested = 1;
                    break;
                } else if (ch == 'l' || ch == 'L') {
                    application.promptLpRate();
                }
            }

            this_thread::sleep_for(chrono::milliseconds(SIM_KEY_POLL_MS));
        }

        application.stop();
        acceptor.stop();
    } catch (...) {
        // Silent mode: никаких сообщений об ошибках в консоль.
        return 1;
    }

    return 0;
}
