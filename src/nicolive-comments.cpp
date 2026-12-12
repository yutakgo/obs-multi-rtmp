#include "pch.h"

#include "nicolive-comments.h"
#include "nicolive-http.h"
#include "json.hpp"

#include <QBoxLayout>
#include <QDoubleSpinBox>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QGraphicsDropShadowEffect>
#include <QPointer>
#include <QRegularExpression>
#include <QScrollBar>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_set>

#include "util/platform.h"

#ifdef _WIN32
#include <Windows.h>
#include <mmsystem.h>
#include <winhttp.h>
#endif

// ニコ生コメントの受信（N Air の NdgrClient と同じ流れ）と VOICEVOX 読み上げ。
// コメントの形式は https://github.com/n-air-app/nicolive-comment-protobuf の .proto に合わせている。

namespace {

using json = nlohmann::json;

const char* kSettingsFile = "nicolive-comment-settings.json";
const char* kVoicevoxBase = "http://127.0.0.1:50021";
constexpr int kMaxItems = 1000;     // ドックに残すコメント数
constexpr int kMaxReadChars = 60;   // これより長いコメントは途中まで読む
constexpr size_t kMaxQueue = 15;    // 読み上げ待ちの上限（超えたら古いものから捨てる）

QString U(const char* s)
{
    return QString::fromUtf8(s);
}

std::string ConfigFilePath(const char* name)
{
    char* p = obs_module_config_path(name);
    std::string s = p ? p : "";
    bfree(p);
    return s;
}

void EnsureConfigDir()
{
    char* p = obs_module_config_path("");
    if (p) {
        os_mkdirs(p);
        bfree(p);
    }
}

void SleepWhile(const std::atomic<bool>& stop, int seconds)
{
    for (int i = 0; i < seconds * 10 && !stop; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

// ---- 設定 ----

struct CommentSettings {
    bool readAloud = false;
    int speaker = 3;
    double speed = 1.2;
    double volume = 1.0;
    bool readOperator = false;
    std::string twitchChannel;
};

CommentSettings LoadSettings()
{
    CommentSettings s;
    char* text = os_quick_read_utf8_file(ConfigFilePath(kSettingsFile).c_str());
    if (text) {
        auto j = json::parse(text, nullptr, false);
        bfree(text);
        if (j.is_object()) {
            s.readAloud = j.value("readAloud", false);
            s.speaker = j.value("speaker", 3);
            s.speed = j.value("speed", 1.2);
            s.volume = j.value("volume", 1.0);
            s.readOperator = j.value("readOperator", false);
            s.twitchChannel = j.value("twitchChannel", "");
        }
    }
    return s;
}

void SaveSettings(const CommentSettings& s)
{
    EnsureConfigDir();
    std::string text = json{{"readAloud", s.readAloud}, {"speaker", s.speaker}, {"speed", s.speed}, {"volume", s.volume}, {"readOperator", s.readOperator}, {"twitchChannel", s.twitchChannel}}.dump(2);
    os_quick_write_utf8_file(ConfigFilePath(kSettingsFile).c_str(), text.c_str(), text.size(), false);
}

// ---- protobuf の最小限の読み取り ----

class Pb {
public:
    explicit Pb(std::string_view b) : p_((const uint8_t*)b.data()), end_((const uint8_t*)b.data() + b.size()) {}

    // 次のフィールドを読む。wt=0 なら value、wt=2 なら bytes に入る
    bool Next(uint32_t& field, uint32_t& wt, uint64_t& value, std::string_view& bytes)
    {
        if (p_ >= end_)
            return false;
        uint64_t key;
        if (!Varint(key))
            return false;
        field = (uint32_t)(key >> 3);
        wt = (uint32_t)(key & 7);
        switch (wt) {
        case 0:
            return Varint(value);
        case 1:
            if (end_ - p_ < 8)
                return false;
            p_ += 8;
            return true;
        case 2: {
            uint64_t len;
            if (!Varint(len) || (uint64_t)(end_ - p_) < len)
                return false;
            bytes = std::string_view((const char*)p_, (size_t)len);
            p_ += len;
            return true;
        }
        case 5:
            if (end_ - p_ < 4)
                return false;
            p_ += 4;
            return true;
        default:
            return false;
        }
    }

    bool Varint(uint64_t& v)
    {
        v = 0;
        for (int shift = 0; p_ < end_ && shift < 64; shift += 7) {
            uint8_t b = *p_++;
            v |= (uint64_t)(b & 0x7f) << shift;
            if (!(b & 0x80))
                return true;
        }
        return false;
    }

private:
    const uint8_t* p_;
    const uint8_t* end_;
};

std::string StrField(std::string_view b, uint32_t want)
{
    Pb r(b);
    uint32_t f, wt;
    uint64_t v;
    std::string_view x;
    while (r.Next(f, wt, v, x)) {
        if (f == want && wt == 2)
            return std::string(x);
    }
    return {};
}

uint64_t VarintField(std::string_view b, uint32_t want)
{
    Pb r(b);
    uint32_t f, wt;
    uint64_t v = 0;
    std::string_view x;
    while (r.Next(f, wt, v, x)) {
        if (f == want && wt == 0)
            return v;
    }
    return 0;
}

// 長さ付きで連続して届くメッセージを 1 つずつ取り出す
class DelimitedParser {
public:
    template<class F> void Feed(const char* data, size_t size, F&& onMessage)
    {
        buf_.append(data, size);
        size_t pos = 0;
        for (;;) {
            Pb r(std::string_view(buf_.data() + pos, buf_.size() - pos));
            uint64_t len;
            size_t before = buf_.size() - pos;
            if (!r.Varint(len))
                break;
            // Varint が読んだ分を数える
            size_t header = 0;
            {
                const uint8_t* q = (const uint8_t*)buf_.data() + pos;
                while (header < before && (q[header] & 0x80))
                    header++;
                header++;
            }
            if (before - header < len)
                break;
            onMessage(std::string_view(buf_.data() + pos + header, (size_t)len));
            pos += header + (size_t)len;
        }
        buf_.erase(0, pos);
    }

private:
    std::string buf_;
};

// ---- コメント ----

struct Comment {
    enum class Kind { Chat, Notice, Gift, Operator };
    enum class Platform { Nico, Twitch };
    Kind kind = Kind::Chat;
    Platform platform = Platform::Nico;
    int no = 0;
    std::string name;
    std::string user;
    std::string content;
};

void DecodeChat(std::string_view b, Comment& c)
{
    Pb r(b);
    uint32_t f, wt;
    uint64_t v;
    std::string_view x;
    while (r.Next(f, wt, v, x)) {
        if (f == 1 && wt == 2)
            c.content = std::string(x);
        else if (f == 2 && wt == 2)
            c.name = std::string(x);
        else if (f == 5 && wt == 0)
            c.user = std::to_string(v);
        else if (f == 6 && wt == 2 && c.user.empty())
            c.user = std::string(x);
        else if (f == 8 && wt == 0)
            c.no = (int)v;
    }
}

const char* NoticeLabel(uint32_t field)
{
    switch (field) {
    case 1: return "市場";
    case 2: return "引用";
    case 3: return "エモーション";
    case 4: return "クルーズ";
    case 5: return "延長";
    case 6:
    case 8: return "ランキング";
    case 7: return "来場";
    case 9: return "サポーター";
    case 10: return "レベルアップ";
    default: return "お知らせ";
    }
}

// ChunkedMessage を読んで、表示するものがあれば true
bool DecodeChunkedMessage(std::string_view b, std::string& id, Comment& c)
{
    bool got = false;
    Pb r(b);
    uint32_t f, wt;
    uint64_t v;
    std::string_view x;
    while (r.Next(f, wt, v, x)) {
        if (f == 1 && wt == 2) { // meta
            id = StrField(x, 1);
        } else if (f == 4 && wt == 2) { // NicoliveState -> marquee -> display -> operator_comment
            Pb st(x);
            uint32_t f2, wt2;
            uint64_t v2;
            std::string_view marquee;
            while (st.Next(f2, wt2, v2, marquee)) {
                if (f2 != 4 || wt2 != 2)
                    continue;
                Pb mq(marquee);
                std::string_view display;
                while (mq.Next(f2, wt2, v2, display)) {
                    if (f2 != 1 || wt2 != 2)
                        continue;
                    Pb dp(display);
                    std::string_view oc;
                    while (dp.Next(f2, wt2, v2, oc)) {
                        if (f2 == 1 && wt2 == 2) {
                            c.kind = Comment::Kind::Operator;
                            c.content = StrField(oc, 1);
                            c.name = StrField(oc, 2);
                            got = !c.content.empty();
                        }
                    }
                }
            }
        } else if (f == 2 && wt == 2) { // NicoliveMessage
            Pb m(x);
            uint32_t f2, wt2;
            uint64_t v2;
            std::string_view y;
            while (m.Next(f2, wt2, v2, y)) {
                if (wt2 != 2)
                    continue;
                if (f2 == 1 || f2 == 20) { // chat / overflowed_chat
                    c.kind = Comment::Kind::Chat;
                    DecodeChat(y, c);
                    got = !c.content.empty();
                } else if (f2 == 7) { // simple_notification
                    Pb n(y);
                    uint32_t f3, wt3;
                    uint64_t v3;
                    std::string_view z;
                    while (n.Next(f3, wt3, v3, z)) {
                        if (wt3 == 2) {
                            c.kind = Comment::Kind::Notice;
                            c.name = NoticeLabel(f3);
                            c.content = std::string(z);
                            got = true;
                            break;
                        }
                    }
                } else if (f2 == 8) { // gift
                    c.kind = Comment::Kind::Gift;
                    std::string who = StrField(y, 3);
                    std::string item = StrField(y, 6);
                    std::string msg = StrField(y, 5);
                    uint64_t point = VarintField(y, 4);
                    c.content = (who.empty() ? std::string("誰か") : who) + " さんが「" + item + "」を贈りました（" +
                                std::to_string(point) + "pt）";
                    if (!msg.empty())
                        c.content += " " + msg;
                    got = true;
                }
            }
        }
    }
    return got;
}

// ---- コメントサーバー（NDGR）との接続 ----

struct NdgrSession {
    std::atomic<bool> stop{false};
    int gen = 0;
};

class Dedup {
public:
    bool Insert(const std::string& id)
    {
        if (!set_.insert(id).second)
            return false;
        order_.push_back(id);
        if (order_.size() > 3000) {
            set_.erase(order_.front());
            order_.pop_front();
        }
        return true;
    }

private:
    std::unordered_set<std::string> set_;
    std::deque<std::string> order_;
};

void EmitComment(int gen, Comment c);
void EmitStatus(int gen, QString text);

void ReadSegment(const std::shared_ptr<NdgrSession>& s, const std::string& uri, Dedup& dedup)
{
    DelimitedParser parser;
    nicolive::HttpOptions o;
    o.receiveTimeoutMs = 60000;
    o.onData = [&](const char* d, size_t n) {
        parser.Feed(d, n, [&](std::string_view msg) {
            std::string id;
            Comment c;
            if (!DecodeChunkedMessage(msg, id, c))
                return;
            if (!id.empty() && !dedup.Insert(id))
                return;
            EmitComment(s->gen, std::move(c));
        });
        return !s->stop;
    };
    nicolive::HttpFetch(uri, o);
}

void RunNdgr(std::shared_ptr<NdgrSession> s, std::string viewUri)
{
    Dedup dedup;
    std::string next = "now";
    int failures = 0;
    bool connected = false;
    EmitStatus(s->gen, U("コメントサーバーに接続しています…"));

    while (!s->stop) {
        if (next.empty())
            next = "now";
        std::string url = viewUri + (viewUri.find('?') == std::string::npos ? "?" : "&") + "at=" + next;
        next.clear();

        DelimitedParser parser;
        nicolive::HttpOptions o;
        o.receiveTimeoutMs = 60000;
        o.onData = [&](const char* d, size_t n) {
            parser.Feed(d, n, [&](std::string_view entry) {
                if (s->stop)
                    return;
                Pb r(entry);
                uint32_t f, wt;
                uint64_t v;
                std::string_view x;
                while (r.Next(f, wt, v, x)) {
                    if (f == 1 && wt == 2) { // segment（previous=3, backward=2 は過去分なので読まない）
                        std::string uri = StrField(x, 3);
                        if (!uri.empty()) {
                            if (!connected) {
                                connected = true;
                                EmitStatus(s->gen, U("コメントを受信中"));
                            }
                            ReadSegment(s, uri, dedup);
                        }
                    } else if (f == 4 && wt == 2) { // next
                        uint64_t at = VarintField(x, 1);
                        if (at)
                            next = std::to_string((int64_t)at);
                    }
                }
            });
            return !s->stop;
        };

        auto r = nicolive::HttpFetch(url, o);
        if (s->stop)
            break;
        if (!r.error.empty() || r.status < 200 || r.status >= 300) {
            failures++;
            connected = false;
            std::string why = !r.error.empty() ? r.error : "HTTP " + std::to_string(r.status);
            EmitStatus(s->gen, U("コメントサーバーとの接続が切れました。再接続します…（") +
                                   QString::fromStdString(why) + U("）"));
            SleepWhile(s->stop, (std::min)(failures * 3, 30));
            next.clear();
            continue;
        }
        failures = 0;
        if (next.empty())
            SleepWhile(s->stop, 2);
    }
}

// ---- VOICEVOX 読み上げ ----

class Tts {
public:
    static Tts& Get()
    {
        static Tts* t = new Tts(); // OBS 終了まで使うので解放しない
        return *t;
    }

    void Push(std::string text, int speaker, double speed, double volume)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() >= kMaxQueue)
            queue_.pop_front();
        queue_.push_back({std::move(text), speaker, speed, volume});
        if (!started_) {
            started_ = true;
            std::thread([this]() { Loop(); }).detach();
        }
        cv_.notify_one();
    }

    void Clear()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
    }

private:
    struct Item {
        std::string text;
        int speaker;
        double speed;
        double volume;
    };

    void Loop()
    {
        for (;;) {
            Item item;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() { return !queue_.empty(); });
                item = std::move(queue_.front());
                queue_.pop_front();
            }
            std::string error;
            if (!Speak(item, error))
                ReportError(error);
        }
    }

    static bool Speak(const Item& item, std::string& error)
    {
        std::string speaker = std::to_string(item.speaker);
        nicolive::HttpOptions q;
        q.method = "POST";
        auto query = nicolive::HttpFetch(std::string(kVoicevoxBase) + "/audio_query?speaker=" + speaker +
                                             "&text=" + nicolive::UrlEncode(item.text),
                                         q);
        if (!query.error.empty() || query.status != 200) {
            error = query.error.empty() ? "HTTP " + std::to_string(query.status) : query.error;
            return false;
        }
        auto j = json::parse(query.body, nullptr, false);
        if (!j.is_object()) {
            error = "audio_query";
            return false;
        }
        j["speedScale"] = item.speed;
        j["volumeScale"] = item.volume;
        std::string body = j.dump();

        nicolive::HttpOptions s;
        s.method = "POST";
        s.headers = {{"Content-Type", "application/json"}};
        s.body = &body;
        s.receiveTimeoutMs = 30000;
        auto wav = nicolive::HttpFetch(std::string(kVoicevoxBase) + "/synthesis?speaker=" + speaker, s);
        if (!wav.error.empty() || wav.status != 200 || wav.body.empty()) {
            error = wav.error.empty() ? "HTTP " + std::to_string(wav.status) : wav.error;
            return false;
        }
#ifdef _WIN32
        if (!PlaySoundA(wav.body.data(), nullptr, SND_MEMORY | SND_SYNC | SND_NODEFAULT)) {
            error = "PlaySound failed";
            return false;
        }
#endif
        return true;
    }

    static void ReportError(const std::string& error);

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Item> queue_;
    bool started_ = false;
};

// ---- Twitch チャット（匿名で読むだけ。IRC over WebSocket） ----

struct TwitchSession {
    std::atomic<bool> stop{false};
    int gen = 0;
#ifdef _WIN32
    std::mutex mutex;
    HINTERNET ws = nullptr;
#endif
    void Stop()
    {
        stop = true;
#ifdef _WIN32
        std::lock_guard<std::mutex> lock(mutex);
        if (ws) {
            WinHttpCloseHandle(ws); // 受信待ちを止める
            ws = nullptr;
        }
#endif
    }
};

void EmitTwitchComment(int gen, Comment c);
void EmitTwitchStatus(int gen, QString text);

// IRC のタグ（@a=b;c=d）から値を取り出す
std::string IrcTag(const std::string& tags, const char* key)
{
    std::string k = std::string(key) + "=";
    size_t pos = 0;
    while (pos < tags.size()) {
        size_t end = tags.find(';', pos);
        if (end == std::string::npos)
            end = tags.size();
        if (tags.compare(pos, k.size(), k) == 0)
            return tags.substr(pos + k.size(), end - pos - k.size());
        pos = end + 1;
    }
    return {};
}

std::string UnescapeTag(const std::string& v)
{
    std::string out;
    for (size_t i = 0; i < v.size(); i++) {
        if (v[i] == '\\' && i + 1 < v.size()) {
            char n = v[++i];
            out += n == 's' ? ' ' : n == ':' ? ';' : n == '\\' ? '\\' : n;
        } else {
            out += v[i];
        }
    }
    return out;
}

// 1 行を処理する。返事が必要なら reply に入れる
void HandleIrcLine(const std::shared_ptr<TwitchSession>& s, const std::string& line, std::string& reply,
                   bool& joined)
{
    if (line.empty())
        return;
    if (line.rfind("PING", 0) == 0) {
        reply = "PONG" + line.substr(4) + "\r\n";
        return;
    }
    std::string rest = line;
    std::string tags;
    if (rest[0] == '@') {
        size_t sp = rest.find(' ');
        if (sp == std::string::npos)
            return;
        tags = rest.substr(1, sp - 1);
        rest = rest.substr(sp + 1);
    }
    std::string prefix;
    if (!rest.empty() && rest[0] == ':') {
        size_t sp = rest.find(' ');
        if (sp == std::string::npos)
            return;
        prefix = rest.substr(1, sp - 1);
        rest = rest.substr(sp + 1);
    }
    size_t sp = rest.find(' ');
    std::string command = rest.substr(0, sp);
    if (command == "JOIN" && !joined) {
        joined = true;
        EmitTwitchStatus(s->gen, U("Twitch：コメントを受信中"));
        return;
    }
    if (command != "PRIVMSG" || sp == std::string::npos)
        return;
    size_t colon = rest.find(" :", sp);
    if (colon == std::string::npos)
        return;
    std::string text = rest.substr(colon + 2);
    if (text.rfind("\x01" "ACTION ", 0) == 0) {
        text = text.substr(8);
        if (!text.empty() && text.back() == '\x01')
            text.pop_back();
    }

    Comment c;
    c.platform = Comment::Platform::Twitch;
    c.kind = Comment::Kind::Chat;
    c.content = text;
    c.name = UnescapeTag(IrcTag(tags, "display-name"));
    if (c.name.empty())
        c.name = prefix.substr(0, prefix.find('!'));
    EmitTwitchComment(s->gen, std::move(c));
}

#ifdef _WIN32
bool WsSend(HINTERNET ws, const std::string& text)
{
    return WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, (PVOID)text.data(),
                                (DWORD)text.size()) == NO_ERROR;
}

// 1 回つないで、切れるまで受信する。受信まで行けたら true
bool TwitchConnectOnce(const std::shared_ptr<TwitchSession>& s, const std::string& channel, std::string& error)
{
    HINTERNET hs = WinHttpOpen(L"obs-multi-rtmp-twitch/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hs) {
        error = "WinHttpOpen failed";
        return false;
    }
    HINTERNET hc = WinHttpConnect(hs, L"irc-ws.chat.twitch.tv", INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET hr = hc ? WinHttpOpenRequest(hc, L"GET", L"/", nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                      : nullptr;
    HINTERNET ws = nullptr;
    if (hr && WinHttpSetOption(hr, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) &&
        WinHttpSendRequest(hr, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hr, nullptr)) {
        ws = WinHttpWebSocketCompleteUpgrade(hr, 0);
    }
    if (!ws)
        error = "connect failed (" + std::to_string(GetLastError()) + ")";
    if (hr)
        WinHttpCloseHandle(hr);

    bool received = false;
    if (ws) {
        {
            std::lock_guard<std::mutex> lock(s->mutex);
            if (s->stop) {
                WinHttpCloseHandle(ws);
                ws = nullptr;
            } else {
                s->ws = ws;
            }
        }
        if (ws) {
            int n = 10000 + (int)(GetTickCount() % 80000);
            WsSend(ws, "CAP REQ :twitch.tv/tags\r\n");
            WsSend(ws, "NICK justinfan" + std::to_string(n) + "\r\n");
            WsSend(ws, "JOIN #" + channel + "\r\n");

            std::string pending;
            std::vector<char> buf(16384);
            bool joined = false;
            while (!s->stop) {
                DWORD read = 0;
                WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
                DWORD rc = WinHttpWebSocketReceive(ws, buf.data(), (DWORD)buf.size(), &read, &type);
                if (rc != NO_ERROR) {
                    error = "receive failed (" + std::to_string(rc) + ")";
                    break;
                }
                if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                    error = "closed";
                    break;
                }
                pending.append(buf.data(), read);
                if (type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE ||
                    type == WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE)
                    continue;
                size_t pos = 0;
                for (;;) {
                    size_t eol = pending.find("\r\n", pos);
                    if (eol == std::string::npos)
                        break;
                    std::string reply;
                    HandleIrcLine(s, pending.substr(pos, eol - pos), reply, joined);
                    if (!reply.empty())
                        WsSend(ws, reply);
                    pos = eol + 2;
                }
                pending.erase(0, pos);
                if (joined)
                    received = true;
            }
            std::lock_guard<std::mutex> lock(s->mutex);
            if (s->ws) {
                WinHttpCloseHandle(s->ws);
                s->ws = nullptr;
            }
        }
    }
    if (hc)
        WinHttpCloseHandle(hc);
    WinHttpCloseHandle(hs);
    return received;
}
#else
bool TwitchConnectOnce(const std::shared_ptr<TwitchSession>&, const std::string&, std::string& error)
{
    error = "this OS is not supported yet";
    return false;
}
#endif

void RunTwitch(std::shared_ptr<TwitchSession> s, std::string channel)
{
    int failures = 0;
    while (!s->stop) {
        EmitTwitchStatus(s->gen, U("Twitch：接続しています…"));
        std::string error;
        bool ok = TwitchConnectOnce(s, channel, error);
        if (s->stop)
            break;
        failures = ok ? 1 : failures + 1;
        EmitTwitchStatus(s->gen, U("Twitch：接続が切れました。再接続します…（") + QString::fromStdString(error) +
                                     U("）"));
        SleepWhile(s->stop, (std::min)(failures * 3, 30));
    }
}

// チャンネル名を整える（URL を貼られても大丈夫なように）
std::string NormalizeTwitchChannel(QString text)
{
    text = text.trimmed().toLower();
    int slash = text.lastIndexOf('/');
    if (slash >= 0)
        text = text.mid(slash + 1);
    if (text.startsWith('#'))
        text = text.mid(1);
    std::string out;
    for (QChar ch : text) {
        char16_t u = ch.unicode();
        if ((u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '_')
            out += (char)u;
    }
    return out;
}

// ---- 見た目 ----

void StyleToggle(QPushButton* btn)
{
    btn->setCheckable(true);
    btn->setStyleSheet("QPushButton { border-radius: 6px; padding: 4px 10px; font-weight: bold;"
                       "  background-color: #2b2d3a; color: #8a8fa8; border: 1px solid #44475a; }"
                       "QPushButton:hover { color: #ff79c6; border: 1px solid #ff79c6; }"
                       "QPushButton:checked { background-color: #ff79c6; color: #1a1b26; border: 1px solid #ff8fd6; }"
                       "QPushButton:checked:hover { background-color: #ff8fd6; border: 1px solid #ffd0ec; }");
}

void ApplyGlow(QPushButton* btn, bool on)
{
    if (on) {
        auto effect = new QGraphicsDropShadowEffect(btn);
        effect->setOffset(0, 0);
        effect->setBlurRadius(18);
        effect->setColor(QColor(255, 110, 200, 170));
        btn->setGraphicsEffect(effect);
    } else {
        btn->setGraphicsEffect(nullptr);
    }
}

QString ReadText(const Comment& c)
{
    QString t = QString::fromStdString(c.content);
    static const QRegularExpression url("https?://\\S+");
    t.replace(url, U("ユーアールエル"));
    t = t.simplified();
    if (t.length() > kMaxReadChars)
        t = t.left(kMaxReadChars) + U("、以下略");
    return t;
}

// ---- ドック ----

class CommentDock;
QPointer<CommentDock> g_dock;
int g_gen = 0;
std::shared_ptr<NdgrSession> g_session;
std::string g_programId;
std::string g_viewUri;
std::string g_session_cookie;
int g_twitchGen = 0;
std::shared_ptr<TwitchSession> g_twitch;

class CommentDock : public QWidget {
public:
    CommentDock()
    {
        settings_ = LoadSettings();

        auto layout = new QVBoxLayout(this);

        auto row = new QHBoxLayout();
        readBtn_ = new QPushButton(this);
        StyleToggle(readBtn_);
        readBtn_->setToolTip(U("コメントを VOICEVOX で読み上げます（VOICEVOX を起動しておいてください）"));
        row->addWidget(readBtn_);

        speakerBox_ = new QComboBox(this);
        speakerBox_->setMinimumContentsLength(10);
        speakerBox_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        speakerBox_->setToolTip(U("読み上げの声"));
        row->addWidget(speakerBox_, 1);

        speedBox_ = new QDoubleSpinBox(this);
        speedBox_->setRange(0.5, 2.0);
        speedBox_->setSingleStep(0.1);
        speedBox_->setDecimals(1);
        speedBox_->setSuffix(U("倍"));
        speedBox_->setToolTip(U("読み上げの速さ"));
        row->addWidget(speedBox_);

        auto refreshBtn = new QPushButton(U("更新"), this);
        refreshBtn->setToolTip(U("VOICEVOX の声の一覧を読み込み直す"));
        
        row->addWidget(refreshBtn);
        layout->addLayout(row);

        auto row2 = new QHBoxLayout();
        auto volLabel = new QLabel(U("音量"), this);
        row2->addWidget(volLabel);
        volumeBox_ = new QDoubleSpinBox(this);
        volumeBox_->setRange(0.0, 2.0);
        volumeBox_->setSingleStep(0.1);
        volumeBox_->setDecimals(1);
        volumeBox_->setSuffix(U("倍"));
        volumeBox_->setToolTip(U("読み上げの音量"));
        row2->addWidget(volumeBox_);
        auto testBtn = new QPushButton(U("試し読み"), this);
        testBtn->setToolTip(U("今の声・速さ・音量で読み上げてみる"));
        row2->addWidget(testBtn);
        readOperatorBox_ = new QCheckBox(U("放送者コメントも読む"), this);
        row2->addWidget(readOperatorBox_);
        row2->addStretch(1);
        layout->addLayout(row2);

        statusLabel_ = new QLabel(this);
        statusLabel_->setWordWrap(true);
        statusLabel_->setStyleSheet("color: #a9b1d6;");
        layout->addWidget(statusLabel_);

        auto twitchRow = new QHBoxLayout();
        twitchRow->addWidget(new QLabel(U("Twitch"), this));
        twitchEdit_ = new QLineEdit(this);
        twitchEdit_->setPlaceholderText(U("チャンネル名（空なら接続しない）"));
        twitchEdit_->setText(QString::fromStdString(settings_.twitchChannel));
        twitchRow->addWidget(twitchEdit_, 1);
        layout->addLayout(twitchRow);

        twitchStatus_ = new QLabel(this);
        twitchStatus_->setStyleSheet("color: #a9b1d6;");
        layout->addWidget(twitchStatus_);

        log_ = new QPlainTextEdit(this);
        log_->setReadOnly(true);
        log_->setMaximumBlockCount(kMaxItems);
        log_->setUndoRedoEnabled(false);
        layout->addWidget(log_, 1);

        auto postRow = new QHBoxLayout();
        postEdit_ = new QLineEdit(this);
        postEdit_->setPlaceholderText(U("放送者コメントを送る（Enter で送信）"));
        postEdit_->setMaxLength(80);
        postRow->addWidget(postEdit_, 1);
        postBtn_ = new QPushButton(U("送信"), this);
        postRow->addWidget(postBtn_);
        layout->addLayout(postRow);
        connect(postEdit_, &QLineEdit::returnPressed, this, [this]() { Post(); });
        connect(postBtn_, &QPushButton::clicked, this, [this]() { Post(); });
        UpdatePostEnabled();

        readBtn_->setChecked(settings_.readAloud);
        speedBox_->setValue(settings_.speed);
        volumeBox_->setValue(settings_.volume);
        readOperatorBox_->setChecked(settings_.readOperator);
        UpdateReadBtn();

        connect(readBtn_, &QPushButton::toggled, this, [this](bool on) {
            settings_.readAloud = on;
            SaveSettings(settings_);
            UpdateReadBtn();
            if (!on)
                Tts::Get().Clear();
        });
        connect(speedBox_, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this](double v) {
            settings_.speed = v;
            SaveSettings(settings_);
        });
        connect(speakerBox_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int index) {
            if (loadingSpeakers_ || index < 0)
                return;
            settings_.speaker = speakerBox_->itemData(index).toInt();
            SaveSettings(settings_);
        });
        connect(volumeBox_, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this](double v) {
            settings_.volume = v;
            SaveSettings(settings_);
        });
        connect(readOperatorBox_, &QCheckBox::toggled, this, [this](bool on) {
            settings_.readOperator = on;
            SaveSettings(settings_);
        });
        connect(testBtn, &QPushButton::clicked, this, [this]() {
            SetStatus(U("試し読みしています…"));
            Tts::Get().Push(U("コメントの読み上げテストです").toStdString(), settings_.speaker, settings_.speed,
                            settings_.volume);
        });
        connect(refreshBtn, &QPushButton::clicked, this, [this]() { LoadSpeakers(); });
        connect(twitchEdit_, &QLineEdit::editingFinished, this, [this]() {
            std::string channel = NormalizeTwitchChannel(twitchEdit_->text());
            twitchEdit_->setText(QString::fromStdString(channel));
            if (channel == settings_.twitchChannel)
                return;
            settings_.twitchChannel = channel;
            SaveSettings(settings_);
            StartTwitch();
        });

        g_dock = this;
        SetStatus(g_programId.empty() ? U("放送中の番組はありません（ニコ生パネルでログイン設定をしてください）")
                                      : U("コメントサーバーに接続しています…"));
        LoadSpeakers();
        StartTwitch();
    }

    void AddComment(const Comment& c)
    {
        QString text = QString::fromStdString(c.content).toHtmlEscaped();
        QString tag = c.platform == Comment::Platform::Twitch
                          ? U("<span style='color:#9146ff; font-weight:bold;'>Tw</span> ")
                          : U("<span style='color:#6272a4;'>ニコ</span> ");
        QString line;
        switch (c.kind) {
        case Comment::Kind::Chat: {
            QString who;
            if (!c.name.empty())
                who = QString::fromStdString(c.name);
            else if (!c.user.empty())
                who = QString::fromStdString(c.user).left(10);
            else
                who = U("匿名");
            QString no = c.no > 0 ? U("<span style='color:#6272a4;'>") + QString::number(c.no) + U("</span> ")
                                  : QString();
            line = no + U("<span style='color:#8be9fd;'>") + who.toHtmlEscaped() + U("</span>：") + text;
            break;
        }
        case Comment::Kind::Notice:
            line = U("<span style='color:#8be9fd;'>【") + QString::fromStdString(c.name).toHtmlEscaped() + U("】") +
                   text + U("</span>");
            break;
        case Comment::Kind::Gift:
            line = U("<span style='color:#ff79c6;'>【ギフト】") + text + U("</span>");
            break;
        case Comment::Kind::Operator:
            line = U("<span style='color:#f1fa8c; font-weight:bold;'>【放送者】") + text + U("</span>");
            break;
        }
        Append(tag + line);

        if (settings_.readAloud && (c.kind == Comment::Kind::Chat ||
                                    (c.kind == Comment::Kind::Operator && settings_.readOperator))) {
            QString t = ReadText(c);
            if (!t.isEmpty())
                Tts::Get().Push(t.toStdString(), settings_.speaker, settings_.speed, settings_.volume);
        }
    }

    void OnConnect(const std::string& programId)
    {
        AppendInfo(QString::fromStdString(programId) + U(" のコメントを表示します"));
    }

    void AppendInfo(const QString& text)
    {
        Append(U("<span style='color:#8a8fa8;'>") + text.toHtmlEscaped() + U("</span>"));
    }

    void Append(const QString& html)
    {
        auto bar = log_->verticalScrollBar();
        const bool atBottom = bar->value() >= bar->maximum() - 4;
        const int keep = bar->value();
        log_->appendHtml(html);
        if (atBottom)
            bar->setValue(bar->maximum());
        else
            bar->setValue(keep);
    }

    void SetTwitchStatus(const QString& text) { twitchStatus_->setText(text); }

    void StartTwitch()
    {
        if (g_twitch)
            g_twitch->Stop();
        g_twitch.reset();
        ++g_twitchGen;
        if (settings_.twitchChannel.empty()) {
            SetTwitchStatus(U("Twitch：未接続（チャンネル名を入れると接続します）"));
            return;
        }
        AppendInfo(U("Twitch #") + QString::fromStdString(settings_.twitchChannel) + U(" のコメントを表示します"));
        auto s = std::make_shared<TwitchSession>();
        s->gen = g_twitchGen;
        g_twitch = s;
        std::thread(RunTwitch, s, settings_.twitchChannel).detach();
    }

    void SetStatus(const QString& text) { statusLabel_->setText(text); }

    void UpdatePostEnabled()
    {
        const bool can = !g_programId.empty() && !g_session_cookie.empty() && !posting_;
        postEdit_->setEnabled(!g_programId.empty() && !g_session_cookie.empty());
        postBtn_->setEnabled(can);
    }

    void SetTtsError(const QString& text)
    {
        ttsError_ = text;
        statusLabel_->setText(text);
    }

private:
    void UpdateReadBtn()
    {
        readBtn_->setText(U(readBtn_->isChecked() ? "読み上げ ON" : "読み上げ OFF"));
        ApplyGlow(readBtn_, readBtn_->isChecked());
    }

    void Post()
    {
        QString text = postEdit_->text().trimmed();
        if (text.isEmpty() || posting_ || g_programId.empty() || g_session_cookie.empty())
            return;
        posting_ = true;
        UpdatePostEnabled();
        QPointer<CommentDock> self(this);
        std::thread([self, programId = g_programId, session = g_session_cookie, body = text.toStdString()]() {
            std::string json_body = json{{"text", body}, {"isPermCommand", false}}.dump();
            nicolive::HttpOptions o;
            o.method = "PUT";
            o.headers = {{"Cookie", "user_session=" + session},
                         {"X-Niconico-Session", session},
                         {"Content-Type", "application/json"},
                         {"Accept", "application/json"}};
            o.body = &json_body;
            auto r = nicolive::HttpFetch("https://live2.nicovideo.jp/watch/" + programId + "/operator_comment", o);
            bool ok = r.error.empty() && r.status >= 200 && r.status < 300;
            std::string why = !r.error.empty() ? r.error : "HTTP " + std::to_string(r.status);
            GetGlobalService().RunInUIThread([self, ok, why]() {
                if (!self)
                    return;
                self->posting_ = false;
                if (ok) {
                    self->postEdit_->clear();
                    self->SetStatus(U("放送者コメントを送りました"));
                } else {
                    self->SetStatus(U("放送者コメントを送れませんでした（") + QString::fromStdString(why) + U("）"));
                }
                self->UpdatePostEnabled();
            });
        }).detach();
    }

    void LoadSpeakers()
    {
        QPointer<CommentDock> self(this);
        std::thread([self]() {
            auto r = nicolive::HttpFetch(std::string(kVoicevoxBase) + "/speakers", nicolive::HttpOptions());
            std::vector<std::pair<std::string, int>> list;
            if (r.error.empty() && r.status == 200) {
                auto j = json::parse(r.body, nullptr, false);
                if (j.is_array()) {
                    for (auto& sp : j) {
                        std::string name = sp.value("name", "");
                        auto styles = sp.find("styles");
                        if (styles == sp.end() || !styles->is_array())
                            continue;
                        for (auto& st : *styles) {
                            if (!st.is_object() || !st.contains("id"))
                                continue;
                            list.push_back({name + "（" + st.value("name", "") + "）", st.value("id", 0)});
                        }
                    }
                }
            }
            bool ok = !list.empty();
            GetGlobalService().RunInUIThread([self, list, ok]() {
                if (self)
                    self->OnSpeakers(list, ok);
            });
        }).detach();
    }

    void OnSpeakers(const std::vector<std::pair<std::string, int>>& list, bool ok)
    {
        loadingSpeakers_ = true;
        speakerBox_->clear();
        int select = -1;
        for (auto& sp : list) {
            speakerBox_->addItem(QString::fromStdString(sp.first), sp.second);
            if (sp.second == settings_.speaker)
                select = speakerBox_->count() - 1;
        }
        if (select < 0) {
            speakerBox_->addItem(U("話者 ID ") + QString::number(settings_.speaker) +
                                     (ok ? QString() : U("（VOICEVOX 未起動）")),
                                 settings_.speaker);
            select = speakerBox_->count() - 1;
        }
        speakerBox_->setCurrentIndex(select);
        loadingSpeakers_ = false;
        if (!ok)
            SetStatus(U("VOICEVOX につながりませんでした。起動してから「更新」を押してください"));
    }

    CommentSettings settings_;
    QPushButton* readBtn_ = nullptr;
    QComboBox* speakerBox_ = nullptr;
    QDoubleSpinBox* speedBox_ = nullptr;
    QDoubleSpinBox* volumeBox_ = nullptr;
    QCheckBox* readOperatorBox_ = nullptr;
    QLabel* statusLabel_ = nullptr;
    QPlainTextEdit* log_ = nullptr;
    QLineEdit* twitchEdit_ = nullptr;
    QLabel* twitchStatus_ = nullptr;
    QLineEdit* postEdit_ = nullptr;
    QPushButton* postBtn_ = nullptr;
    QString ttsError_;
    bool loadingSpeakers_ = false;
    bool posting_ = false;
};

void EmitComment(int gen, Comment c)
{
    GetGlobalService().RunInUIThread([gen, c = std::move(c)]() {
        if (g_dock && gen == g_gen)
            g_dock->AddComment(c);
    });
}

void EmitStatus(int gen, QString text)
{
    GetGlobalService().RunInUIThread([gen, text]() {
        if (g_dock && gen == g_gen)
            g_dock->SetStatus(text);
    });
}

void EmitTwitchComment(int gen, Comment c)
{
    GetGlobalService().RunInUIThread([gen, c = std::move(c)]() {
        if (g_dock && gen == g_twitchGen)
            g_dock->AddComment(c);
    });
}

void EmitTwitchStatus(int gen, QString text)
{
    GetGlobalService().RunInUIThread([gen, text]() {
        if (g_dock && gen == g_twitchGen)
            g_dock->SetTwitchStatus(text);
    });
}

void Tts::ReportError(const std::string& error)
{
    static std::atomic<int64_t> lastReport{0};
    int64_t now = (int64_t)time(nullptr);
    if (now - lastReport < 10) // 同じエラーを連続で出さない
        return;
    lastReport = now;
    blog(LOG_WARNING, TAG "nicolive: voicevox failed: %s", error.c_str());
    QString text = U("読み上げに失敗しました。VOICEVOX が起動しているか確かめてください（") +
                   QString::fromStdString(error) + U("）");
    GetGlobalService().RunInUIThread([text]() {
        if (g_dock)
            g_dock->SetTtsError(text);
    });
}

} // namespace

QWidget* CreateNicoliveCommentDock()
{
    return new CommentDock();
}

void NicoliveCommentsSetProgram(const std::string& programId, const std::string& viewUri,
                                const std::string& session)
{
    g_session_cookie = session;
    if (programId == g_programId && viewUri == g_viewUri) {
        if (g_dock)
            g_dock->UpdatePostEnabled();
        return;
    }

    if (g_session)
        g_session->stop = true;
    g_session.reset();
    g_programId = programId;
    g_viewUri = viewUri;
    ++g_gen;

    if (g_dock)
        g_dock->UpdatePostEnabled();
    if (programId.empty()) {
        if (g_dock)
            g_dock->SetStatus(U("放送中の番組はありません"));
        return;
    }
    if (viewUri.empty()) {
        if (g_dock)
            g_dock->SetStatus(U("コメントサーバーの情報を取得できませんでした"));
        return;
    }

    if (g_dock)
        g_dock->OnConnect(programId);
    auto s = std::make_shared<NdgrSession>();
    s->gen = g_gen;
    g_session = s;
    std::thread(RunNdgr, s, viewUri).detach();
}
