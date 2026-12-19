#include "pch.h"

#include "nicolive-comments.h"
#include "nicolive-http.h"
#include "json.hpp"

#include <QBoxLayout>
#include <QDoubleSpinBox>
#include <QDesktopServices>
#include <QInputDialog>
#include <QLineEdit>
#include <QMenu>
#include <QToolButton>
#include <QTimer>
#include <QUrl>
#include <QClipboard>
#include <QGuiApplication>
#include <QPlainTextEdit>
#include <QGraphicsDropShadowEffect>
#include <QPointer>
#include <QRegularExpression>
#include <QScrollBar>
#include <QStringList>
#include <QTime>
#include <QDateTime>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <cstring>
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
    std::string twitchClientId;
    int postTarget = 0; // 0=ニコ生 1=Twitch 2=YouTube 3=すべて
    std::string youtubeUrl;
    bool alertVoice = true;
    bool overlayBadge = true;
    std::string overlaySelfName = "ずんだ";
    std::string overlayTheme = "neon";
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
            s.twitchClientId = j.value("twitchClientId", "");
            s.postTarget = j.value("postTarget2", 0);
            s.youtubeUrl = j.value("youtubeUrl", "");
            s.alertVoice = j.value("alertVoice", true);
            s.overlayBadge = j.value("overlayBadge", true);
            s.overlaySelfName = j.value("overlaySelfName", std::string("ずんだ"));
            s.overlayTheme = j.value("overlayTheme", std::string("neon"));
        }
    }
    return s;
}

void SaveSettings(const CommentSettings& s)
{
    EnsureConfigDir();
    std::string text = json{{"readAloud", s.readAloud}, {"speaker", s.speaker}, {"speed", s.speed}, {"volume", s.volume}, {"readOperator", s.readOperator}, {"twitchChannel", s.twitchChannel},
                            {"twitchClientId", s.twitchClientId}, {"postTarget2", s.postTarget}, {"youtubeUrl", s.youtubeUrl}, {"alertVoice", s.alertVoice}, {"overlayBadge", s.overlayBadge}, {"overlaySelfName", s.overlaySelfName}, {"overlayTheme", s.overlayTheme}}.dump(2);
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
    enum class Platform { Nico, Twitch, Youtube };
    Kind kind = Kind::Chat;
    Platform platform = Platform::Nico;
    bool self = false; // 自分が送ったもの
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

    // お知らせは待ち行列の先頭に入れて、すぐ読む
    void PushFront(std::string text, int speaker, double speed, double volume)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.push_front({std::move(text), speaker, speed, volume});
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

// ---- Twitch チャット（IRC over WebSocket。ログインしていれば投稿もできる） ----

struct TwitchAuth {
    std::string clientId;
    std::string access;
    std::string refresh;
    std::string login;
};

const char* kTwitchTokenFile = "twitch-token.bin";
std::mutex g_authMutex;
TwitchAuth g_auth;

TwitchAuth GetAuth()
{
    std::lock_guard<std::mutex> lock(g_authMutex);
    return g_auth;
}

void SetAuth(const TwitchAuth& a)
{
    std::lock_guard<std::mutex> lock(g_authMutex);
    g_auth = a;
}

void SaveAuthTokens(const TwitchAuth& a)
{
    EnsureConfigDir();
    std::string text = json{{"access", a.access}, {"refresh", a.refresh}, {"login", a.login}}.dump();
    nicolive::SaveProtectedFile(ConfigFilePath(kTwitchTokenFile), text);
}

void LoadAuthTokens(TwitchAuth& a)
{
    auto j = json::parse(nicolive::LoadProtectedFile(ConfigFilePath(kTwitchTokenFile)), nullptr, false);
    if (!j.is_object())
        return;
    a.access = j.value("access", "");
    a.refresh = j.value("refresh", "");
    a.login = j.value("login", "");
}

void DeleteAuthTokens()
{
    os_unlink(ConfigFilePath(kTwitchTokenFile).c_str());
}

nicolive::HttpResult PostForm(const std::string& url, const std::string& form)
{
    nicolive::HttpOptions o;
    o.method = "POST";
    o.headers = {{"Content-Type", "application/x-www-form-urlencoded"}};
    o.body = &form;
    return nicolive::HttpFetch(url, o);
}

bool ValidateToken(const std::string& access, std::string& login, int& status)
{
    nicolive::HttpOptions o;
    o.headers = {{"Authorization", "OAuth " + access}};
    auto r = nicolive::HttpFetch("https://id.twitch.tv/oauth2/validate", o);
    status = r.status;
    if (r.status != 200)
        return false;
    auto j = json::parse(r.body, nullptr, false);
    if (!j.is_object())
        return false;
    login = j.value("login", "");
    return !login.empty();
}

bool RefreshToken(TwitchAuth& a)
{
    auto r = PostForm("https://id.twitch.tv/oauth2/token",
                      "grant_type=refresh_token&refresh_token=" + nicolive::UrlEncode(a.refresh) +
                          "&client_id=" + nicolive::UrlEncode(a.clientId));
    if (r.status != 200)
        return false;
    auto j = json::parse(r.body, nullptr, false);
    if (!j.is_object() || !j.contains("access_token"))
        return false;
    a.access = j.value("access_token", "");
    a.refresh = j.value("refresh_token", a.refresh);
    return !a.access.empty();
}

// トークンを確かめて、期限切れなら更新する。使えるなら true
bool EnsureTwitchAuth(TwitchAuth& a, std::string& error)
{
    std::string login;
    int status = 0;
    if (ValidateToken(a.access, login, status)) {
        a.login = login;
        return true;
    }
    if (status == 401 && !a.refresh.empty() && !a.clientId.empty() && RefreshToken(a) &&
        ValidateToken(a.access, login, status)) {
        a.login = login;
        SaveAuthTokens(a);
        SetAuth(a);
        return true;
    }
    error = status == 401 ? "ログインの期限が切れました。ログインし直してください" : "HTTP " + std::to_string(status);
    return false;
}

struct TwitchSession {
    std::atomic<bool> stop{false};
    std::atomic<bool> authed{false};
    std::atomic<bool> authFailed{false};
    std::string channel;
    std::string login;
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
    if (command == "NOTICE" && line.find("authentication failed") != std::string::npos) {
        s->authFailed = true;
        return;
    }
    if (command == "JOIN" && !joined) {
        joined = true;
        if (!s->login.empty()) {
            s->authed = true;
            EmitTwitchStatus(s->gen, U("Twitch：コメントを受信中（") + QString::fromStdString(s->login) +
                                         U(" でログイン中）"));
        } else {
            EmitTwitchStatus(s->gen, U("Twitch：コメントを受信中（読むだけ）"));
        }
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
bool WsSendLocked(const std::shared_ptr<TwitchSession>& s, const std::string& text)
{
    std::lock_guard<std::mutex> lock(s->mutex);
    return s->ws && WsSend(s->ws, text);
}

bool TwitchConnectOnce(const std::shared_ptr<TwitchSession>& s, const std::string& channel,
                       const TwitchAuth& auth, std::string& error)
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
            WsSendLocked(s, "CAP REQ :twitch.tv/tags\r\n");
            if (!s->login.empty()) {
                WsSendLocked(s, "PASS oauth:" + auth.access + "\r\n");
                WsSendLocked(s, "NICK " + s->login + "\r\n");
            } else {
                int n = 10000 + (int)(GetTickCount() % 80000);
                WsSendLocked(s, "NICK justinfan" + std::to_string(n) + "\r\n");
            }
            WsSendLocked(s, "JOIN #" + channel + "\r\n");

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
                        WsSendLocked(s, reply);
                    pos = eol + 2;
                }
                pending.erase(0, pos);
                if (joined)
                    received = true;
                if (s->authFailed) {
                    error = "login failed";
                    break;
                }
            }
            s->authed = false;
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
bool TwitchConnectOnce(const std::shared_ptr<TwitchSession>&, const std::string&, const TwitchAuth&,
                       std::string& error)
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
        TwitchAuth auth = GetAuth();
        s->login.clear();
        s->authFailed = false;
        if (!auth.access.empty()) {
            std::string authError;
            if (EnsureTwitchAuth(auth, authError))
                s->login = auth.login;
            else
                EmitTwitchStatus(s->gen, U("Twitch：ログインを確認できませんでした（") +
                                             QString::fromStdString(authError) + U("）。読むだけで接続します"));
        }
        std::string error;
        bool ok = TwitchConnectOnce(s, channel, auth, error);
        if (s->stop)
            break;
        failures = ok ? 1 : failures + 1;
        EmitTwitchStatus(s->gen, U("Twitch：接続が切れました。再接続します…（") + QString::fromStdString(error) +
                                     U("）"));
        SleepWhile(s->stop, (std::min)(failures * 3, 30));
    }
}

// Twitch へコメントを送る（UI スレッドから）
bool TwitchSend(const std::shared_ptr<TwitchSession>& s, std::string text, std::string& error)
{
    if (!s || !s->authed) {
        error = "Twitch にログインしていません";
        return false;
    }
    for (auto& ch : text) {
        if (ch == '\r' || ch == '\n')
            ch = ' ';
    }
#ifdef _WIN32
    if (!WsSendLocked(s, "PRIVMSG #" + s->channel + " :" + text + "\r\n")) {
        error = "送信に失敗しました";
        return false;
    }
    return true;
#else
    error = "this OS is not supported yet";
    return false;
#endif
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

// ---- YouTube ライブチャット（公式 API。OAuth はテレビ・入力制限デバイス向けの方式） ----

struct YoutubeAuth {
    std::string clientId;
    std::string clientSecret;
    std::string access;
    std::string refresh;
    int64_t expiresAt = 0;
};

const char* kYoutubeTokenFile = "youtube-token.bin";
// デバイス方式では youtube.force-ssl が断られるので、同じくチャット投稿ができる youtube を頼む
const char* kYoutubeScope = "https://www.googleapis.com/auth/youtube";
std::mutex g_ytAuthMutex;
YoutubeAuth g_ytAuth;

YoutubeAuth GetYtAuth()
{
    std::lock_guard<std::mutex> lock(g_ytAuthMutex);
    return g_ytAuth;
}

void SetYtAuth(const YoutubeAuth& a)
{
    std::lock_guard<std::mutex> lock(g_ytAuthMutex);
    g_ytAuth = a;
}

void SaveYtAuth(const YoutubeAuth& a)
{
    EnsureConfigDir();
    std::string text = json{{"clientId", a.clientId},
                            {"clientSecret", a.clientSecret},
                            {"access", a.access},
                            {"refresh", a.refresh},
                            {"expiresAt", a.expiresAt}}
                           .dump();
    nicolive::SaveProtectedFile(ConfigFilePath(kYoutubeTokenFile), text);
}

YoutubeAuth LoadYtAuth()
{
    YoutubeAuth a;
    auto j = json::parse(nicolive::LoadProtectedFile(ConfigFilePath(kYoutubeTokenFile)), nullptr, false);
    if (j.is_object()) {
        a.clientId = j.value("clientId", "");
        a.clientSecret = j.value("clientSecret", "");
        a.access = j.value("access", "");
        a.refresh = j.value("refresh", "");
        a.expiresAt = j.value("expiresAt", (int64_t)0);
    }
    return a;
}

// アクセストークンが切れかけていたら更新する。使えるなら true
bool EnsureYtToken(YoutubeAuth& a, std::string& error)
{
    if (a.refresh.empty()) {
        error = "ログインしていません";
        return false;
    }
    if (!a.access.empty() && a.expiresAt - (int64_t)time(nullptr) > 120)
        return true;
    auto r = PostForm("https://oauth2.googleapis.com/token",
                      "grant_type=refresh_token&refresh_token=" + nicolive::UrlEncode(a.refresh) +
                          "&client_id=" + nicolive::UrlEncode(a.clientId) +
                          "&client_secret=" + nicolive::UrlEncode(a.clientSecret));
    auto j = json::parse(r.body, nullptr, false);
    if (r.status != 200 || !j.is_object() || !j.contains("access_token")) {
        error = r.status == 400 || r.status == 401 ? "ログインの期限が切れました。ログインし直してください"
                                                   : (!r.error.empty() ? r.error : "HTTP " + std::to_string(r.status));
        return false;
    }
    a.access = j.value("access_token", "");
    a.expiresAt = (int64_t)time(nullptr) + j.value("expires_in", 3600);
    if (j.contains("refresh_token"))
        a.refresh = j.value("refresh_token", a.refresh);
    SaveYtAuth(a);
    SetYtAuth(a);
    return true;
}

nicolive::HttpResult YtGet(const std::string& url, const std::string& access)
{
    nicolive::HttpOptions o;
    o.headers = {{"Authorization", "Bearer " + access}, {"Accept", "application/json"}};
    return nicolive::HttpFetch(url, o);
}

std::string YtErrorReason(const std::string& body)
{
    auto j = json::parse(body, nullptr, false);
    if (!j.is_object() || !j.contains("error") || !j["error"].is_object())
        return {};
    auto& e = j["error"];
    if (e.contains("errors") && e["errors"].is_array() && !e["errors"].empty() && e["errors"][0].is_object())
        return e["errors"][0].value("reason", "");
    return e.value("status", "");
}

struct YoutubeSession {
    std::atomic<bool> stop{false};
    std::atomic<bool> authed{false};
    int gen = 0;
    std::mutex mutex;
    std::string liveChatId; // mutex で守る
};

void EmitYoutubeComment(int gen, Comment c);
void EmitYoutubeStatus(int gen, QString text);

// JSON 配列として少しずつ届く応答から、要素（オブジェクト）を 1 つずつ取り出す
class JsonArrayStream {
public:
    template<class F> void Feed(const char* data, size_t size, F&& onObject)
    {
        for (size_t i = 0; i < size; i++) {
            char ch = data[i];
            if (depth_ == 0) {
                if (ch == '{') {
                    depth_ = 1;
                    cur_.assign(1, ch);
                    inString_ = escape_ = false;
                }
                continue;
            }
            cur_ += ch;
            if (inString_) {
                if (escape_)
                    escape_ = false;
                else if (ch == '\\')
                    escape_ = true;
                else if (ch == '"')
                    inString_ = false;
                continue;
            }
            if (ch == '"')
                inString_ = true;
            else if (ch == '{')
                depth_++;
            else if (ch == '}' && --depth_ == 0)
                onObject(cur_);
        }
    }

private:
    std::string cur_;
    int depth_ = 0;
    bool inString_ = false;
    bool escape_ = false;
};

void HandleYoutubeItem(const std::shared_ptr<YoutubeSession>& s, const json& item)
{
    if (!item.is_object())
        return;
    auto snippet = item.value("snippet", json::object());
    auto author = item.value("authorDetails", json::object());
    std::string type = snippet.value("type", "");
    std::string message = snippet.value("displayMessage", "");

    Comment c;
    c.platform = Comment::Platform::Youtube;
    c.name = author.value("displayName", "");
    c.self = author.value("isChatOwner", false);
    if (type == "textMessageEvent") {
        c.kind = Comment::Kind::Chat;
        c.content = message;
    } else if (type == "superChatEvent" || type == "superStickerEvent") {
        c.kind = Comment::Kind::Gift;
        auto details = snippet.value(type == "superChatEvent" ? "superChatDetails" : "superStickerDetails",
                                     json::object());
        std::string amount = details.value("amountDisplayString", "");
        c.content = c.name + " さんのスーパーチャット（" + amount + "）";
        std::string comment = details.value("userComment", "");
        if (!comment.empty())
            c.content += " " + comment;
    } else if (!message.empty()) {
        c.kind = Comment::Kind::Notice;
        c.name = "YouTube";
        c.content = message;
    } else {
        return;
    }
    if (c.content.empty())
        return;
    EmitYoutubeComment(s->gen, std::move(c));
}

void RunYoutube(std::shared_ptr<YoutubeSession> s)
{
    while (!s->stop) {
        YoutubeAuth auth = GetYtAuth();
        std::string error;
        if (!EnsureYtToken(auth, error)) {
            EmitYoutubeStatus(s->gen, U("YouTube：") + QString::fromStdString(error));
            return;
        }

        // 今配信中のライブ（自分のチャンネル）を探す
        auto r = YtGet("https://www.googleapis.com/youtube/v3/liveBroadcasts?part=snippet&broadcastStatus=active"
                       "&broadcastType=all&maxResults=5",
                       auth.access);
        std::string chatId;
        if (r.status == 200) {
            auto j = json::parse(r.body, nullptr, false);
            if (j.is_object() && j.contains("items") && j["items"].is_array()) {
                for (auto& it : j["items"]) {
                    if (!it.is_object())
                        continue;
                    chatId = it.value("snippet", json::object()).value("liveChatId", "");
                    if (!chatId.empty())
                        break;
                }
            }
        } else {
            std::string reason = YtErrorReason(r.body);
            EmitYoutubeStatus(s->gen, U("YouTube：ライブの確認に失敗しました（") +
                                          QString::fromStdString(reason.empty() ? "HTTP " + std::to_string(r.status)
                                                                                : reason) +
                                          U("）"));
            SleepWhile(s->stop, reason == "quotaExceeded" ? 600 : 60);
            continue;
        }
        if (chatId.empty()) {
            s->authed = true;
            EmitYoutubeStatus(s->gen, U("YouTube：配信中のライブはありません（1分ごとに確認）"));
            SleepWhile(s->stop, 60);
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(s->mutex);
            s->liveChatId = chatId;
        }
        s->authed = true;
        EmitYoutubeStatus(s->gen, U("YouTube：コメントを受信中"));

        // コメントを受け取り続ける（1 回の接続は 10 秒ほどで切れるので、nextPageToken でつなぎ直す）
        std::string pageToken;
        bool first = true;
        bool ended = false;
        int failures = 0;
        while (!s->stop && !ended) {
            if (!EnsureYtToken(auth, error)) {
                EmitYoutubeStatus(s->gen, U("YouTube：") + QString::fromStdString(error));
                s->authed = false;
                return;
            }
            const auto started = std::chrono::steady_clock::now();
            std::string url = "https://youtube.googleapis.com/youtube/v3/liveChat/messages/stream?liveChatId=" +
                              nicolive::UrlEncode(chatId) + "&part=snippet,authorDetails&maxResults=200";
            if (!pageToken.empty())
                url += "&pageToken=" + nicolive::UrlEncode(pageToken);

            JsonArrayStream parser;
            nicolive::HttpOptions o;
            o.headers = {{"Authorization", "Bearer " + auth.access}, {"Accept", "application/json"}};
            o.receiveTimeoutMs = 40000;
            const bool skipHistory = first; // 最初の応答は過去分なので表示しない
            o.onData = [&](const char* d, size_t n) {
                parser.Feed(d, n, [&](const std::string& text) {
                    auto j = json::parse(text, nullptr, false);
                    if (!j.is_object())
                        return;
                    if (j.contains("nextPageToken") && j["nextPageToken"].is_string())
                        pageToken = j["nextPageToken"].get<std::string>();
                    if (j.contains("offlineAt"))
                        ended = true;
                    if (!skipHistory && j.contains("items") && j["items"].is_array()) {
                        for (auto& item : j["items"])
                            HandleYoutubeItem(s, item);
                    }
                });
                return !s->stop;
            };
            auto res = nicolive::HttpFetch(url, o);
            first = false;
            if (s->stop)
                break;
            if (res.status >= 400) {
                std::string reason = YtErrorReason(res.body);
                if (reason == "liveChatEnded" || reason == "liveChatNotFound" || res.status == 404) {
                    ended = true;
                    break;
                }
                failures++;
                EmitYoutubeStatus(s->gen, U("YouTube：コメントの受信に失敗しました（") +
                                              QString::fromStdString(reason.empty() ? "HTTP " + std::to_string(res.status)
                                                                                    : reason) +
                                              U("）"));
                SleepWhile(s->stop, reason == "quotaExceeded" ? 600 : (std::min)(failures * 5, 60));
                continue;
            }
            if (failures) {
                failures = 0;
                EmitYoutubeStatus(s->gen, U("YouTube：コメントを受信中"));
            }
            // すぐ切れたときに呼びすぎないよう、1 回あたり最低 5 秒あける（クォータ節約）
            auto elapsed = std::chrono::steady_clock::now() - started;
            if (elapsed < std::chrono::seconds(5))
                std::this_thread::sleep_for(std::chrono::seconds(5) - elapsed);
        }
        {
            std::lock_guard<std::mutex> lock(s->mutex);
            s->liveChatId.clear();
        }
        if (ended && !s->stop) {
            EmitYoutubeStatus(s->gen, U("YouTube：ライブが終わりました"));
            SleepWhile(s->stop, 30);
        }
    }
}

std::string YoutubeChatId(const std::shared_ptr<YoutubeSession>& s)
{
    if (!s)
        return {};
    std::lock_guard<std::mutex> lock(s->mutex);
    return s->liveChatId;
}

// ---- 配信画面に出すコメント（OBS のブラウザソースで読む HTML と JSON を書き出す） ----

const char* kOverlayHtml = R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><style>
html,body{margin:0;background:transparent;overflow:hidden;font-family:"Noto Sans JP","Yu Gothic UI","Meiryo",sans-serif}
#list{position:absolute;left:0;right:0;bottom:0;padding:12px;display:flex;flex-direction:column;gap:8px}
.c{position:relative;overflow:hidden;border-radius:10px;padding:8px 12px 8px 16px;color:#fff;
 background:linear-gradient(90deg,rgba(48,26,72,.86),rgba(24,24,42,.82) 55%,rgba(18,40,58,.74));
 font-size:var(--size,22px);line-height:1.45;word-break:break-word;animation:in .3s ease-out}
.c::before{content:'';position:absolute;left:0;top:0;bottom:0;width:4px;background:linear-gradient(180deg,#b13eba,#8b4db7 50%,#3f66b5);
 background-size:4px var(--h,100vh);background-position:0 calc(-1*var(--y,0px));background-repeat:no-repeat}
body.mono .c{background:rgba(18,20,28,.84)}
body.mono .c::before{background:#1fbeff}
.c.out{animation:out .6s forwards}
.b{display:inline-block;font-size:.6em;font-weight:bold;padding:1px 7px;border-radius:6px;margin-right:6px;vertical-align:middle}
.nico{background:#d6d6d6;color:#1a1b26}.tw{background:#9146ff;color:#fff}.yt{background:#ff4e45;color:#fff}
.n{color:#fff;font-weight:bold;margin-right:8px}
body.nobadge .b{display:none}
@keyframes in{from{opacity:0;transform:translateX(-24px)}to{opacity:1;transform:none}}
@keyframes out{to{opacity:0}}
</style></head><body><div id="list"></div><script>
const P=new URLSearchParams(location.search);
const MAX=+(P.get('max')||10), LIFE=+(P.get('life')||0)*1000;
if(P.get('theme')==='mono')document.body.classList.add('mono');
if(P.get('size'))document.documentElement.style.setProperty('--size',P.get('size')+'px');
const list=document.getElementById('list');let last=-1,reset=null;const shown=new Map();
const esc=s=>String(s).replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]));
// 線のグラデは画面(ソース)全体で1本：上にあるコメントほどマゼンタ、下ほど青
function lines(){const H=innerHeight;for(const e of list.children){e.style.setProperty('--h',H+'px');e.style.setProperty('--y',e.getBoundingClientRect().top+'px');}}
addEventListener('resize',lines);
const CLS={nico:'nico',twitch:'tw',youtube:'yt'},LAB={nico:'ニコ',twitch:'Tw',youtube:'YT'};
async function tick(){
 try{
  const d=await (await fetch('comments.json?t='+Date.now(),{cache:'no-store'})).json();
  if(d.reset!==reset){reset=d.reset;list.innerHTML='';last=-1;shown.clear();}
  document.body.classList.toggle('nobadge',d.badge===false);
  if(!P.get('theme'))document.body.classList.toggle('mono',d.theme==='mono');
  for(const c of d.items){
   if(c.id<=last){const o=shown.get(c.id);if(o){const n=o.querySelector('.n');if(n&&n.textContent!==c.name)n.textContent=c.name;}continue;}
   last=c.id;
   const e=document.createElement('div');e.className='c'+(c.self?' self':'');shown.set(c.id,e);
   e.innerHTML='<span class="b '+(CLS[c.p]||'nico')+'">'+(LAB[c.p]||'')+'</span><span class="n">'+esc(c.name)+'</span>'+esc(c.text);
   list.appendChild(e);
   if(LIFE)setTimeout(()=>{e.classList.add('out');setTimeout(()=>{e.remove();shown.delete(c.id);},700)},LIFE);
   while(list.children.length>MAX){shown.forEach((v,k)=>{if(v===list.firstChild)shown.delete(k);});list.firstChild.remove();}
  }
 }catch(e){}
 lines();
 setTimeout(tick,700);
}
tick();
</script></body></html>
)HTML";

class Overlay {
public:
    static Overlay& Get()
    {
        static Overlay o;
        return o;
    }

    std::string HtmlPath() { return ConfigFilePath("overlay/comments.html"); }

    void Init()
    {
        if (inited_)
            return;
        inited_ = true;
        os_mkdirs(ConfigFilePath("overlay").c_str());
        // 更新で見た目が変わったときのため、起動のたびに書き直す
        os_quick_write_utf8_file(HtmlPath().c_str(), kOverlayHtml, strlen(kOverlayHtml), false);
        reset_ = (int64_t)time(nullptr) * 1000;
        Write();
    }

    void Add(const std::string& platform, const std::string& name, const std::string& text, bool self)
    {
        Init();
        items_.push_back(json{{"id", nextId_++}, {"p", platform}, {"name", name}, {"text", text}, {"self", self}});
        while (items_.size() > 30)
            items_.pop_front();
        Write();
    }

    // 自分のコメントに出す名前。変えると、もう出ている分も含めて切り替わる
    void SetSelfName(const std::string& name)
    {
        selfName_ = name;
        if (inited_)
            Write();
    }

    void SetTheme(const std::string& theme)
    {
        theme_ = theme;
        if (inited_)
            Write();
    }

    void SetBadge(bool on)
    {
        badge_ = on;
        if (inited_)
            Write();
    }

    void Clear()
    {
        Init();
        items_.clear();
        reset_++;
        Write();
    }

private:
    void Write()
    {
        json arr = json::array();
        for (auto it : items_) {
            if (it.value("self", false) && !selfName_.empty())
                it["name"] = selfName_;
            arr.push_back(it);
        }
        std::string text = json{{"reset", reset_}, {"badge", badge_}, {"theme", theme_}, {"items", arr}}.dump();
        os_quick_write_utf8_file_safe(ConfigFilePath("overlay/comments.json").c_str(), text.c_str(), text.size(),
                                      false, "tmp", nullptr);
    }

    bool inited_ = false;
    int64_t nextId_ = 1;
    int64_t reset_ = 0;
    bool badge_ = true;
    std::string selfName_;
    std::string theme_ = "neon";
    std::deque<json> items_;
};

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
int g_ytGen = 0;
std::shared_ptr<YoutubeSession> g_youtube;

// 幅が足りないときに折り返して並べるレイアウト（ドックを細くしても使えるように）
class FlowLayout : public QLayout {
public:
    explicit FlowLayout(int spacing = 6) : spacing_(spacing) { setContentsMargins(0, 0, 0, 0); }
    ~FlowLayout() override
    {
        while (QLayoutItem* item = takeAt(0))
            delete item;
    }
    void addItem(QLayoutItem* item) override { items_.append(item); }
    int count() const override { return (int)items_.size(); }
    QLayoutItem* itemAt(int index) const override
    {
        return index >= 0 && index < items_.size() ? items_[index] : nullptr;
    }
    QLayoutItem* takeAt(int index) override
    {
        return index >= 0 && index < items_.size() ? items_.takeAt(index) : nullptr;
    }
    Qt::Orientations expandingDirections() const override { return {}; }
    bool hasHeightForWidth() const override { return true; }
    int heightForWidth(int width) const override { return DoLayout(QRect(0, 0, width, 0), true); }
    void setGeometry(const QRect& rect) override
    {
        QLayout::setGeometry(rect);
        DoLayout(rect, false);
    }
    QSize sizeHint() const override
    {
        int w = 0, h = 0;
        for (QLayoutItem* item : items_) {
            if (item->isEmpty())
                continue;
            QSize sz = item->sizeHint();
            w += sz.width() + (w > 0 ? spacing_ : 0);
            h = (std::max)(h, sz.height());
        }
        return QSize(w, h);
    }
    QSize minimumSize() const override
    {
        QSize size;
        for (QLayoutItem* item : items_)
            if (!item->isEmpty())
                size = size.expandedTo(item->minimumSize());
        return size;
    }

private:
    int DoLayout(const QRect& rect, bool testOnly) const
    {
        int y = rect.y();
        QList<QLayoutItem*> line;
        int lineWidth = 0, lineHeight = 0;
        auto flush = [&]() {
            int x = rect.x();
            for (QLayoutItem* item : line) {
                QSize sz = item->sizeHint();
                if (!testOnly)
                    item->setGeometry(QRect(QPoint(x, y + (lineHeight - sz.height()) / 2), sz));
                x += sz.width() + spacing_;
            }
            if (!line.isEmpty())
                y += lineHeight + spacing_;
            line.clear();
            lineWidth = 0;
            lineHeight = 0;
        };
        for (QLayoutItem* item : items_) {
            if (item->isEmpty())
                continue;
            QSize sz = item->sizeHint();
            int need = lineWidth + (line.isEmpty() ? 0 : spacing_) + sz.width();
            if (!line.isEmpty() && need > rect.width())
                flush();
            lineWidth += (line.isEmpty() ? 0 : spacing_) + sz.width();
            lineHeight = (std::max)(lineHeight, sz.height());
            line.append(item);
        }
        flush();
        return (std::max)(0, y - spacing_ - rect.y());
    }

    QList<QLayoutItem*> items_;
    int spacing_;
};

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
        speakerBox_->setMinimumContentsLength(6);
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

        auto row2 = new FlowLayout();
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
        readOperatorBox_ = new QCheckBox(U("自分のコメントも読む"), this);
        readOperatorBox_->setToolTip(U("放送者コメントや、ここから Twitch に送ったコメントも読み上げます"));
        row2->addWidget(readOperatorBox_);
        alertBox_ = new QCheckBox(U("トラブルを声で"), this);
        alertBox_->setToolTip(U("同時配信が切れた・つながらない・再接続した、ニコ生の番組が終わった、などを声で知らせます"));
        row2->addWidget(alertBox_);
        auto clearBtn = new QPushButton(U("クリア"), this);
        clearBtn->setToolTip(U("表示中のコメントと、読み上げ待ちのコメントを消します"));
        row2->addWidget(clearBtn);
        // テストコメント（配信先には送らず、このドックと配信画面の表示だけ）。押し間違えないよう「…」の中にしまう
        auto testMenuBtn = new QToolButton(this);
        testMenuBtn->setText(U("…"));
        testMenuBtn->setToolTip(U("テストコメントなど"));
        testMenuBtn->setPopupMode(QToolButton::InstantPopup);
        auto testMenu = new QMenu(testMenuBtn);
        auto testOne = testMenu->addAction(U("テストコメントを1件流す"));
        auto testMany = testMenu->addAction(U("テストコメントを5件流す"));
        testMenu->addSeparator();
        testReadAction_ = testMenu->addAction(U("テストコメントも読み上げる"));
        testReadAction_->setCheckable(true);
        testMenuBtn->setMenu(testMenu);
        row2->addWidget(testMenuBtn);
        connect(testOne, &QAction::triggered, this, [this]() { PushTestComments(1); });
        connect(testMany, &QAction::triggered, this, [this]() { PushTestComments(5); });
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
        twitchLoginBtn_ = new QPushButton(this);
        twitchRow->addWidget(twitchLoginBtn_);
        // ログイン中はログアウトを「…」メニューの中にしまっておく（押し間違い防止）
        twitchMenuBtn_ = new QToolButton(this);
        twitchMenuBtn_->setText(U("…"));
        twitchMenuBtn_->setToolTip(U("Twitch のアカウント"));
        twitchMenuBtn_->setPopupMode(QToolButton::InstantPopup);
        auto twitchMenu = new QMenu(twitchMenuBtn_);
        auto logoutAction = twitchMenu->addAction(U("Twitch からログアウト…"));
        twitchMenuBtn_->setMenu(twitchMenu);
        twitchRow->addWidget(twitchMenuBtn_);
        connect(logoutAction, &QAction::triggered, this, [this]() { TwitchLoginOrLogout(); });
        layout->addLayout(twitchRow);

        twitchStatus_ = new QLabel(this);
        twitchStatus_->setStyleSheet("color: #a9b1d6;");
        twitchStatus_->setWordWrap(true);
        layout->addWidget(twitchStatus_);

        auto ytRow = new QHBoxLayout();
        ytRow->addWidget(new QLabel(U("YouTube"), this));
        ytStatus_ = new QLabel(this);
        ytStatus_->setStyleSheet("color: #a9b1d6;");
        ytStatus_->setWordWrap(true);
        ytRow->addWidget(ytStatus_, 1);
        ytLoginBtn_ = new QPushButton(U("ログイン"), this);
        ytLoginBtn_->setToolTip(U("YouTube にログインして、コメントの受信と投稿をできるようにします"));
        ytRow->addWidget(ytLoginBtn_);
        ytMenuBtn_ = new QToolButton(this);
        ytMenuBtn_->setText(U("…"));
        ytMenuBtn_->setToolTip(U("YouTube のアカウント"));
        ytMenuBtn_->setPopupMode(QToolButton::InstantPopup);
        auto ytMenu = new QMenu(ytMenuBtn_);
        auto ytReconnect = ytMenu->addAction(U("ライブを探し直す"));
        auto ytLogout = ytMenu->addAction(U("YouTube からログアウト…"));
        ytMenuBtn_->setMenu(ytMenu);
        ytRow->addWidget(ytMenuBtn_);
        layout->addLayout(ytRow);
        connect(ytLoginBtn_, &QPushButton::clicked, this, [this]() { YoutubeLogin(); });
        connect(ytReconnect, &QAction::triggered, this, [this]() { StartYoutube(); });
        connect(ytLogout, &QAction::triggered, this, [this]() { YoutubeLogout(); });

        auto linkRow = new FlowLayout();
        linkRow->addWidget(new QLabel(U("配信ページ"), this));
        openNicoBtn_ = new QPushButton(U("ニコ生"), this);
        openNicoBtn_->setToolTip(U("放送中の番組ページを開きます"));
        linkRow->addWidget(openNicoBtn_);
        openTwitchBtn_ = new QPushButton(U("Twitch"), this);
        openTwitchBtn_->setToolTip(U("Twitch のチャンネルページを開きます"));
        linkRow->addWidget(openTwitchBtn_);
        openYoutubeBtn_ = new QPushButton(U("YouTube"), this);
        openYoutubeBtn_->setToolTip(U("YouTube のライブページを開きます（右クリックでチャンネルの URL を変更）"));
        openYoutubeBtn_->setContextMenuPolicy(Qt::CustomContextMenu);
        linkRow->addWidget(openYoutubeBtn_);
        auto badgeBox = new QCheckBox(U("マーク"), this);
        badgeBox->setToolTip(U("配信画面のコメントの頭に、配信先のマーク（ニコ／Tw／YT）を付けます"));
        badgeBox->setChecked(settings_.overlayBadge);
        Overlay::Get().SetBadge(settings_.overlayBadge);
        linkRow->addWidget(badgeBox);
        connect(badgeBox, &QCheckBox::toggled, this, [this](bool on) {
            settings_.overlayBadge = on;
            SaveSettings(settings_);
            Overlay::Get().SetBadge(on);
        });
        auto overlayBtn = new QPushButton(U("画面表示"), this);
        overlayBtn->setToolTip(U("配信画面にコメントを出すためのファイルの場所をコピーします"));
        linkRow->addWidget(overlayBtn);
        connect(overlayBtn, &QPushButton::clicked, this, [this]() {
            Overlay::Get().Init();
            QString path = QString::fromStdString(Overlay::Get().HtmlPath());
            path.replace('/', '\\');
            QGuiApplication::clipboard()->setText(path);
            SetStatus(U("画面表示用ファイルの場所をコピーしました。ブラウザソースの「ローカルファイル」に貼ってください"));
        });
        layout->addLayout(linkRow);

        auto nameRow = new QHBoxLayout();
        nameRow->addWidget(new QLabel(U("画面での自分の名前"), this));
        selfNameEdit_ = new QLineEdit(this);
        selfNameEdit_->setText(QString::fromStdString(settings_.overlaySelfName));
        selfNameEdit_->setPlaceholderText(U("空なら各配信先のアカウント名"));
        selfNameEdit_->setMaxLength(30);
        nameRow->addWidget(selfNameEdit_, 1);
        auto themeBox = new QComboBox(this);
        themeBox->addItem(U("ネオン"), QString("neon"));
        themeBox->addItem(U("モノクロ"), QString("mono"));
        themeBox->setCurrentIndex(settings_.overlayTheme == "mono" ? 1 : 0);
        themeBox->setToolTip(U("配信画面のコメントの見た目"));
        nameRow->addWidget(themeBox);
        Overlay::Get().SetTheme(settings_.overlayTheme);
        connect(themeBox, qOverload<int>(&QComboBox::currentIndexChanged), this, [this, themeBox](int index) {
            settings_.overlayTheme = themeBox->itemData(index).toString().toStdString();
            SaveSettings(settings_);
            Overlay::Get().SetTheme(settings_.overlayTheme);
        });
        layout->addLayout(nameRow);
        Overlay::Get().SetSelfName(settings_.overlaySelfName);
        connect(selfNameEdit_, &QLineEdit::editingFinished, this, [this]() {
            std::string name = selfNameEdit_->text().trimmed().toStdString();
            if (name == settings_.overlaySelfName)
                return;
            settings_.overlaySelfName = name;
            SaveSettings(settings_);
            Overlay::Get().SetSelfName(name);
        });
        connect(openNicoBtn_, &QPushButton::clicked, this, [this]() {
            if (!g_programId.empty())
                QDesktopServices::openUrl(
                    QUrl(U("https://live.nicovideo.jp/watch/") + QString::fromStdString(g_programId)));
        });
        connect(openTwitchBtn_, &QPushButton::clicked, this, [this]() {
            if (!settings_.twitchChannel.empty())
                QDesktopServices::openUrl(
                    QUrl(U("https://www.twitch.tv/") + QString::fromStdString(settings_.twitchChannel)));
        });
        connect(openYoutubeBtn_, &QPushButton::clicked, this, [this]() {
            if (settings_.youtubeUrl.empty() && !AskYoutubeUrl())
                return;
            QString url = QString::fromStdString(settings_.youtubeUrl);
            // チャンネルの URL なら、末尾に /live を付けると今のライブ配信が開く
            if (!url.contains(U("watch?")) && !url.contains(U("youtu.be/")) && !url.endsWith(U("/live")))
                url += U("/live");
            QDesktopServices::openUrl(QUrl(url));
        });
        connect(openYoutubeBtn_, &QWidget::customContextMenuRequested, this, [this](const QPoint&) {
            AskYoutubeUrl();
        });

        log_ = new QPlainTextEdit(this);
        log_->setReadOnly(true);
        log_->setMaximumBlockCount(kMaxItems);
        log_->setUndoRedoEnabled(false);
        layout->addWidget(log_, 1);

        auto postRow = new QHBoxLayout();
        postEdit_ = new QLineEdit(this);
        postTarget_ = new QComboBox(this);
        postTarget_->addItem(U("ニコ生"));
        postTarget_->addItem(U("Twitch"));
        postTarget_->addItem(U("YouTube"));
        postTarget_->addItem(U("すべて"));
        postTarget_->setCurrentIndex(settings_.postTarget >= 0 && settings_.postTarget <= 3 ? settings_.postTarget : 0);
        postTarget_->setToolTip(U("送り先（ニコ生は放送者コメントになります）"));
        postRow->addWidget(postTarget_);
        postEdit_->setPlaceholderText(U("コメントを送る（Enter で送信）"));
        postEdit_->setMaxLength(200);
        postRow->addWidget(postEdit_, 1);
        postBtn_ = new QPushButton(U("送信"), this);
        postRow->addWidget(postBtn_);
        layout->addLayout(postRow);
        connect(postEdit_, &QLineEdit::returnPressed, this, [this]() { Post(); });
        connect(postBtn_, &QPushButton::clicked, this, [this]() { Post(); });
        connect(postTarget_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int index) {
            settings_.postTarget = index;
            SaveSettings(settings_);
            UpdatePostEnabled();
        });
        UpdatePostEnabled();

        readBtn_->setChecked(settings_.readAloud);
        speedBox_->setValue(settings_.speed);
        volumeBox_->setValue(settings_.volume);
        readOperatorBox_->setChecked(settings_.readOperator);
        alertBox_->setChecked(settings_.alertVoice);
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
        connect(alertBox_, &QCheckBox::toggled, this, [this](bool on) {
            settings_.alertVoice = on;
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
        connect(clearBtn, &QPushButton::clicked, this, [this]() {
            log_->clear();
            Tts::Get().Clear();
            Overlay::Get().Clear();
        });
        connect(twitchLoginBtn_, &QPushButton::clicked, this, [this]() { TwitchLoginOrLogout(); });
        connect(twitchEdit_, &QLineEdit::editingFinished, this, [this]() {
            std::string channel = NormalizeTwitchChannel(twitchEdit_->text());
            twitchEdit_->setText(QString::fromStdString(channel));
            if (channel == settings_.twitchChannel)
                return;
            settings_.twitchChannel = channel;
            SaveSettings(settings_);
            StartTwitch();
            UpdatePostEnabled();
        });

        g_dock = this;
        SetStatus(g_programId.empty() ? U("放送中の番組はありません（ニコ生パネルでログイン設定をしてください）")
                                      : U("コメントサーバーに接続しています…"));
        {
            TwitchAuth a;
            a.clientId = settings_.twitchClientId;
            LoadAuthTokens(a);
            SetAuth(a);
        }
        UpdateTwitchLoginBtn();
        LoadSpeakers();
        StartTwitch();
        SetYtAuth(LoadYtAuth());
        StartYoutube();
        Overlay::Get().Init();
    }

    // テストコメントを流す（配信先には送らない。表示・配信画面・読み上げの確認用）
    void PushTestComments(int count)
    {
        struct Sample {
            Comment::Platform platform;
            bool self;
            const char* name;
            const char* text;
        };
        static const Sample samples[] = {
            {Comment::Platform::Nico, false, "テストさん", "こんばんは〜"},
            {Comment::Platform::Twitch, false, "test_viewer", "テストコメントです"},
            {Comment::Platform::Youtube, false, "テスト視聴者",
             "長めのテストコメントです。折り返しや線の色の見え方を確認するために、少し長い文章を流しています"},
            {Comment::Platform::Nico, true, "", "放送者のテストコメント"},
            {Comment::Platform::Youtube, false, "テストさん", "8888888"},
        };
        const int n = (int)(sizeof(samples) / sizeof(samples[0]));
        for (int i = 0; i < count; i++) {
            const Sample& sm = samples[(testIndex_ + i) % n];
            Comment c;
            c.platform = sm.platform;
            c.self = sm.self;
            c.kind = sm.self ? Comment::Kind::Operator : Comment::Kind::Chat;
            c.name = sm.name;
            // 自分のコメントの重複よけに引っかからないよう、番号を付ける
            c.content = sm.self ? std::string(sm.text) + " " + std::to_string(++testSerial_) : sm.text;
            QPointer<CommentDock> self(this);
            QTimer::singleShot(i * 900, this, [self, c]() {
                if (self)
                    self->AddComment(c, self->testReadAction_ && self->testReadAction_->isChecked());
            });
        }
        testIndex_ = (testIndex_ + count) % n;
        SetStatus(U("テストコメントを流しました（配信先には送っていません）"));
    }

    void AddComment(const Comment& c, bool canRead = true)
    {
        // 自分が複数の配信先に同時に送ったコメントは、最初に届いた1回だけ表示する（読み上げ・配信画面も）
        if (c.self || c.kind == Comment::Kind::Operator) {
            const QString body = QString::fromStdString(c.content).simplified();
            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            if (!body.isEmpty() && body == lastMineShown_ && nowMs - lastMineShownAt_ < 15000)
                return;
            lastMineShown_ = body;
            lastMineShownAt_ = nowMs;
        }

        QString text = QString::fromStdString(c.content).toHtmlEscaped();
        QString tag = c.platform == Comment::Platform::Twitch
                          ? U("<span style='color:#9146ff; font-weight:bold;'>Tw</span> ")
                      : c.platform == Comment::Platform::Youtube
                          ? U("<span style='color:#ff4e45; font-weight:bold;'>YT</span> ")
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
        // 配信画面用（リスナーと自分のコメントだけ。ギフト・お知らせは出さない）
        if (c.kind == Comment::Kind::Chat || c.kind == Comment::Kind::Operator) {
            std::string platform = c.platform == Comment::Platform::Twitch    ? "twitch"
                                   : c.platform == Comment::Platform::Youtube ? "youtube"
                                                                              : "nico";
            std::string name = c.name;
            if (c.self || c.kind == Comment::Kind::Operator)
                // 配信先ごとにアカウント名が違うので、自分のコメントは名前をそろえる（空ならアカウント名のまま）
                name = !settings_.overlaySelfName.empty() ? settings_.overlaySelfName
                                                          : (c.name.empty() ? std::string("放送者") : c.name);
            else if (name.empty())
                name = c.user.empty() ? std::string("匿名") : QString::fromStdString(c.user).left(10).toStdString();
            Overlay::Get().Add(platform, name, c.content, c.self || c.kind == Comment::Kind::Operator);
        }

        // 届いた時刻を末尾に小さく付ける（読み上げには含めない）
        const QString time = QTime::currentTime().toString("HH:mm");
        Append(tag + line + U(" <span style='color:#6272a4; font-size:small;'>") + time + U("</span>"));

        const bool mine = c.self || c.kind == Comment::Kind::Operator;
        if (canRead && settings_.readAloud && (c.kind == Comment::Kind::Chat || c.kind == Comment::Kind::Operator) &&
            (!mine || settings_.readOperator)) {
            QString t = ReadText(c);
            // 自分が複数の配信先に同時に送ったコメントは、戻ってきた分を1回だけ読む
            if (mine && !t.isEmpty()) {
                const qint64 now = QDateTime::currentMSecsSinceEpoch();
                if (t == lastMineText_ && now - lastMineAt_ < 15000)
                    t.clear();
                else {
                    lastMineText_ = t;
                    lastMineAt_ = now;
                }
            }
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

    void Alert(const QString& text)
    {
        const QString time = QTime::currentTime().toString("HH:mm");
        Append(U("<span style='color:#ff6b6b; font-weight:bold;'>【配信】") + text.toHtmlEscaped() +
               U("</span> <span style='color:#6272a4; font-size:small;'>") + time + U("</span>"));
        if (settings_.alertVoice)
            Tts::Get().PushFront(text.toStdString(), settings_.speaker, settings_.speed,
                                 (std::max)(settings_.volume, 0.3));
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
        s->channel = settings_.twitchChannel;
        g_twitch = s;
        std::thread(RunTwitch, s, settings_.twitchChannel).detach();
    }

    void SetStatus(const QString& text) { statusLabel_->setText(text); }

    void UpdatePostEnabled()
    {
        const int target = postTarget_->currentIndex();
        const bool nico = !g_programId.empty() && !g_session_cookie.empty();
        const bool twitch = g_twitch && g_twitch->authed;
        const bool youtube = !YoutubeChatId(g_youtube).empty();
        const bool can = target == 0 ? nico : target == 1 ? twitch : target == 2 ? youtube : (nico || twitch || youtube);
        postEdit_->setEnabled(can);
        postBtn_->setEnabled(can && !posting_);
        openNicoBtn_->setEnabled(!g_programId.empty());
        openTwitchBtn_->setEnabled(!settings_.twitchChannel.empty());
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
        if (text.isEmpty() || posting_)
            return;
        const int target = postTarget_->currentIndex();
        const bool toNico = (target == 0 || target == 3) && !g_programId.empty() && !g_session_cookie.empty();
        const bool toTwitch = (target == 1 || target == 3) && g_twitch && g_twitch->authed;
        const std::string ytChat = (target == 2 || target == 3) ? YoutubeChatId(g_youtube) : std::string();
        if (!toNico && !toTwitch && ytChat.empty())
            return;

        QStringList results;
        if (!ytChat.empty())
            PostYoutube(ytChat, text.toStdString());
        if (toTwitch) {
            std::string error;
            if (TwitchSend(g_twitch, text.toStdString(), error)) {
                results << U("Twitch に送りました");
                Comment c;
                c.platform = Comment::Platform::Twitch;
                c.kind = Comment::Kind::Chat;
                c.self = true;
                c.name = g_twitch->login;
                c.content = text.toStdString();
                AddComment(c); // Twitch は自分の発言が戻ってこないので、ここで表示する
            } else {
                results << U("Twitch に送れませんでした（") + QString::fromStdString(error) + U("）");
            }
        }
        postEdit_->clear();
        if (!toNico) {
            SetStatus(results.join(U("／")));
            return;
        }

        posting_ = true;
        UpdatePostEnabled();
        QPointer<CommentDock> self(this);
        std::thread([self, results, programId = g_programId, session = g_session_cookie, body = text.toStdString()]() {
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
            GetGlobalService().RunInUIThread([self, results, ok, why]() {
                if (!self)
                    return;
                self->posting_ = false;
                QStringList all = results;
                if (ok)
                    all.prepend(U("ニコ生に放送者コメントを送りました"));
                else
                    all.prepend(U("ニコ生に送れませんでした（") + QString::fromStdString(why) + U("）"));
                self->SetStatus(all.join(U("／")));
                self->UpdatePostEnabled();
            });
        }).detach();
    }

    bool AskYoutubeUrl()
    {
        bool ok = false;
        QString url = QInputDialog::getText(this, U("YouTube のチャンネル"),
                                            U("YouTube のチャンネルの URL を貼り付けてください\n（例：https://www.youtube.com/@xxxx）"),
                                            QLineEdit::Normal, QString::fromStdString(settings_.youtubeUrl), &ok)
                          .trimmed();
        if (!ok || url.isEmpty())
            return false;
        if (!url.startsWith(U("https://")) && !url.startsWith(U("http://")))
            url = U("https://") + url;
        while (url.endsWith('/'))
            url.chop(1);
        settings_.youtubeUrl = url.toStdString();
        SaveSettings(settings_);
        return true;
    }

public:
    // ---- YouTube ----

    void SetYoutubeStatus(const QString& text)
    {
        ytStatus_->setText(text);
        const bool loggedIn = !GetYtAuth().refresh.empty();
        ytLoginBtn_->setVisible(!loggedIn);
        ytMenuBtn_->setVisible(loggedIn);
    }

    void StartYoutube()
    {
        if (g_youtube)
            g_youtube->stop = true;
        g_youtube.reset();
        ++g_ytGen;
        if (GetYtAuth().refresh.empty()) {
            SetYoutubeStatus(U("未接続（ログインすると受信・投稿できます）"));
            return;
        }
        auto s = std::make_shared<YoutubeSession>();
        s->gen = g_ytGen;
        g_youtube = s;
        SetYoutubeStatus(U("YouTube：接続しています…"));
        std::thread(RunYoutube, s).detach();
    }

    void YoutubeLogout()
    {
        if (QMessageBox::question(this, U("YouTube"), U("YouTube のログインを解除しますか？")) != QMessageBox::Yes)
            return;
        YoutubeAuth keep = GetYtAuth();
        YoutubeAuth cleared;
        cleared.clientId = keep.clientId;
        cleared.clientSecret = keep.clientSecret;
        SetYtAuth(cleared);
        SaveYtAuth(cleared);
        StartYoutube();
    }

    void PostYoutube(const std::string& chatId, const std::string& text)
    {
        QPointer<CommentDock> self(this);
        std::thread([self, chatId, text]() {
            YoutubeAuth auth = GetYtAuth();
            std::string error;
            bool ok = false;
            if (EnsureYtToken(auth, error)) {
                std::string body =
                    json{{"snippet",
                          {{"liveChatId", chatId},
                           {"type", "textMessageEvent"},
                           {"textMessageDetails", {{"messageText", text}}}}}}
                        .dump();
                nicolive::HttpOptions o;
                o.method = "POST";
                o.headers = {{"Authorization", "Bearer " + auth.access},
                             {"Content-Type", "application/json"},
                             {"Accept", "application/json"}};
                o.body = &body;
                auto r = nicolive::HttpFetch("https://www.googleapis.com/youtube/v3/liveChat/messages?part=snippet", o);
                ok = r.status == 200;
                if (!ok) {
                    std::string reason = YtErrorReason(r.body);
                    error = !r.error.empty() ? r.error : reason.empty() ? "HTTP " + std::to_string(r.status) : reason;
                }
            }
            GetGlobalService().RunInUIThread([self, ok, error]() {
                if (!self)
                    return;
                // 自分の発言は YouTube から戻ってくるので、ここでは表示しない
                self->SetStatus(ok ? U("YouTube に送りました")
                                   : U("YouTube に送れませんでした（") + QString::fromStdString(error) + U("）"));
            });
        }).detach();
    }

    void YoutubeLogin()
    {
        YoutubeAuth a = GetYtAuth();
        if (a.clientId.empty() || a.clientSecret.empty()) {
            bool ok = false;
            QString id = QInputDialog::getText(
                this, U("YouTube の Client ID"),
                U("Google Cloud で作った OAuth クライアント（種類：テレビと入力機能が制限されたデバイス）の\n"
                  "クライアント ID を貼り付けてください。"),
                QLineEdit::Normal, QString::fromStdString(a.clientId), &ok);
            if (!ok || id.trimmed().isEmpty())
                return;
            QString secret = QInputDialog::getText(this, U("YouTube のクライアント シークレット"),
                                                   U("同じクライアントの「クライアント シークレット」を貼り付けてください。"),
                                                   QLineEdit::Password, QString(), &ok);
            if (!ok || secret.trimmed().isEmpty())
                return;
            a.clientId = id.trimmed().toStdString();
            a.clientSecret = secret.trimmed().toStdString();
            SetYtAuth(a);
            SaveYtAuth(a);
        }

        ytLoginBtn_->setEnabled(false);
        SetYoutubeStatus(U("ログインの準備をしています…"));
        QPointer<CommentDock> self(this);
        std::thread([self, a]() {
            auto finish = [self](bool ok, QString message) {
                GetGlobalService().RunInUIThread([self, ok, message]() {
                    if (!self)
                        return;
                    self->ytLoginBtn_->setEnabled(true);
                    self->SetYoutubeStatus(message);
                    if (ok)
                        self->StartYoutube();
                });
            };
            auto start = PostForm("https://oauth2.googleapis.com/device/code",
                                  "client_id=" + nicolive::UrlEncode(a.clientId) +
                                      "&scope=" + nicolive::UrlEncode(kYoutubeScope));
            auto j = json::parse(start.body, nullptr, false);
            if (start.status != 200 || !j.is_object() || !j.contains("device_code")) {
                std::string code = j.is_object() ? j.value("error", "") : std::string();
                std::string desc = j.is_object() ? j.value("error_description", "") : std::string();
                std::string why = !start.error.empty() ? start.error : "HTTP " + std::to_string(start.status);
                if (!code.empty())
                    why += " " + code + (desc.empty() ? "" : "：" + desc);
                QString hint;
                if (code == "invalid_client" || code == "unauthorized_client") {
                    // Client ID が違う／まだ有効になっていない。次に押したときに入れ直せるようにする
                    YoutubeAuth cleared;
                    SetYtAuth(cleared);
                    SaveYtAuth(cleared);
                    hint = U("Client ID が違うか、作ったばかりでまだ有効になっていません。数分おいてから、もう一度「ログイン」で入れ直してください");
                } else if (code == "invalid_scope") {
                    hint = U("このクライアントでは YouTube の権限を頼めませんでした。クライアントの種類が「テレビと入力が限られたデバイス」か確かめてください");
                } else {
                    hint = U("ログインを始められませんでした");
                }
                finish(false, hint + U("（") + QString::fromStdString(why) + U("）"));
                return;
            }
            std::string deviceCode = j.value("device_code", "");
            std::string userCode = j.value("user_code", "");
            std::string uri = j.value("verification_url", j.value("verification_uri", ""));
            int interval = j.value("interval", 5);
            int expires = j.value("expires_in", 1800);

            GetGlobalService().RunInUIThread([self, userCode, uri]() {
                if (!self)
                    return;
                QGuiApplication::clipboard()->setText(QString::fromStdString(userCode));
                self->SetYoutubeStatus(U("ブラウザでコード ") + QString::fromStdString(userCode) +
                                       U(" を入れて許可してください（コードはコピー済み）"));
                if (uri.rfind("https://", 0) == 0)
                    QDesktopServices::openUrl(QUrl(QString::fromStdString(uri)));
            });

            const int64_t deadline = (int64_t)time(nullptr) + expires;
            while ((int64_t)time(nullptr) < deadline) {
                std::this_thread::sleep_for(std::chrono::seconds(interval));
                auto r = PostForm("https://oauth2.googleapis.com/token",
                                  "client_id=" + nicolive::UrlEncode(a.clientId) +
                                      "&client_secret=" + nicolive::UrlEncode(a.clientSecret) +
                                      "&device_code=" + nicolive::UrlEncode(deviceCode) +
                                      "&grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Adevice_code");
                if (r.status == 200) {
                    auto t = json::parse(r.body, nullptr, false);
                    YoutubeAuth got = a;
                    if (t.is_object()) {
                        got.access = t.value("access_token", "");
                        got.refresh = t.value("refresh_token", "");
                        got.expiresAt = (int64_t)time(nullptr) + t.value("expires_in", 3600);
                    }
                    if (got.refresh.empty()) {
                        finish(false, U("ログインの確認に失敗しました"));
                        return;
                    }
                    SaveYtAuth(got);
                    SetYtAuth(got);
                    finish(true, U("ログインしました"));
                    return;
                }
                if (r.body.find("authorization_pending") != std::string::npos)
                    continue;
                if (r.body.find("slow_down") != std::string::npos) {
                    interval += 5;
                    continue;
                }
                std::string why = r.body.find("access_denied") != std::string::npos
                                      ? std::string("許可されませんでした")
                                      : (!r.error.empty() ? r.error : "HTTP " + std::to_string(r.status));
                finish(false, U("ログインできませんでした（") + QString::fromStdString(why) + U("）"));
                return;
            }
            finish(false, U("時間切れになりました。もう一度「ログイン」を押してください"));
        }).detach();
    }

private:
    void UpdateTwitchLoginBtn()
    {
        const bool loggedIn = !GetAuth().access.empty();
        twitchLoginBtn_->setText(U("ログイン"));
        twitchLoginBtn_->setToolTip(U("Twitch にログインして、ここからコメントを送れるようにします"));
        twitchLoginBtn_->setVisible(!loggedIn);
        twitchMenuBtn_->setVisible(loggedIn);
    }

    void TwitchLoginOrLogout()
    {
        TwitchAuth a = GetAuth();
        if (!a.access.empty()) {
            if (QMessageBox::question(this, U("Twitch"), U("Twitch のログインを解除しますか？")) != QMessageBox::Yes)
                return;
            DeleteAuthTokens();
            TwitchAuth cleared;
            cleared.clientId = settings_.twitchClientId;
            SetAuth(cleared);
            UpdateTwitchLoginBtn();
            StartTwitch();
            return;
        }

        if (settings_.twitchClientId.empty()) {
            bool ok = false;
            QString id = QInputDialog::getText(
                this, U("Twitch の Client ID"),
                U("Twitch Developers（dev.twitch.tv/console）で作ったアプリの Client ID を貼り付けてください。\n"
                  "アプリの「クライアントのタイプ」は「公開」にしてください。"),
                QLineEdit::Normal, QString(), &ok);
            if (!ok || id.trimmed().isEmpty())
                return;
            settings_.twitchClientId = id.trimmed().toStdString();
            SaveSettings(settings_);
        }

        twitchLoginBtn_->setEnabled(false);
        SetTwitchStatus(U("Twitch：ログインの準備をしています…"));
        QPointer<CommentDock> self(this);
        std::thread([self, clientId = settings_.twitchClientId]() {
            const std::string scopes = nicolive::UrlEncode("chat:read chat:edit");
            auto finish = [self](bool ok, QString message) {
                GetGlobalService().RunInUIThread([self, ok, message]() {
                    if (!self)
                        return;
                    self->twitchLoginBtn_->setEnabled(true);
                    self->UpdateTwitchLoginBtn();
                    self->SetTwitchStatus(message);
                    if (ok)
                        self->StartTwitch();
                });
            };

            auto start = PostForm("https://id.twitch.tv/oauth2/device",
                                  "client_id=" + nicolive::UrlEncode(clientId) + "&scopes=" + scopes);
            auto j = json::parse(start.body, nullptr, false);
            if (start.status != 200 || !j.is_object() || !j.contains("device_code")) {
                std::string why = !start.error.empty() ? start.error : "HTTP " + std::to_string(start.status);
                finish(false, U("Twitch：ログインを始められませんでした。Client ID を確かめてください（") +
                                  QString::fromStdString(why) + U("）"));
                return;
            }
            std::string deviceCode = j.value("device_code", "");
            std::string userCode = j.value("user_code", "");
            std::string uri = j.value("verification_uri", "");
            int interval = j.value("interval", 5);
            int expires = j.value("expires_in", 1800);

            GetGlobalService().RunInUIThread([self, userCode, uri]() {
                if (!self)
                    return;
                self->SetTwitchStatus(U("Twitch：ブラウザで「許可」を押してください（コード：") +
                                      QString::fromStdString(userCode) + U("）"));
                if (uri.rfind("https://", 0) == 0)
                    QDesktopServices::openUrl(QUrl(QString::fromStdString(uri)));
            });

            const int64_t deadline = (int64_t)time(nullptr) + expires;
            while ((int64_t)time(nullptr) < deadline) {
                std::this_thread::sleep_for(std::chrono::seconds(interval));
                auto r = PostForm("https://id.twitch.tv/oauth2/token",
                                  "client_id=" + nicolive::UrlEncode(clientId) + "&scopes=" + scopes +
                                      "&device_code=" + nicolive::UrlEncode(deviceCode) +
                                      "&grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Adevice_code");
                if (r.status == 200) {
                    auto t = json::parse(r.body, nullptr, false);
                    TwitchAuth got;
                    got.clientId = clientId;
                    if (t.is_object()) {
                        got.access = t.value("access_token", "");
                        got.refresh = t.value("refresh_token", "");
                    }
                    std::string login;
                    int status = 0;
                    if (got.access.empty() || !ValidateToken(got.access, login, status)) {
                        finish(false, U("Twitch：ログインの確認に失敗しました"));
                        return;
                    }
                    got.login = login;
                    SaveAuthTokens(got);
                    SetAuth(got);
                    finish(true, U("Twitch：") + QString::fromStdString(login) + U(" でログインしました"));
                    return;
                }
                if (r.body.find("authorization_pending") != std::string::npos)
                    continue;
                if (r.body.find("slow_down") != std::string::npos) {
                    interval += 5;
                    continue;
                }
                std::string why = !r.error.empty() ? r.error : "HTTP " + std::to_string(r.status);
                finish(false, U("Twitch：ログインできませんでした（") + QString::fromStdString(why) + U("）"));
                return;
            }
            finish(false, U("Twitch：時間切れになりました。もう一度「ログイン」を押してください"));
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
    QCheckBox* alertBox_ = nullptr;
    QLabel* statusLabel_ = nullptr;
    QPlainTextEdit* log_ = nullptr;
    QLineEdit* twitchEdit_ = nullptr;
    QPushButton* twitchLoginBtn_ = nullptr;
    QToolButton* twitchMenuBtn_ = nullptr;
    QPushButton* openNicoBtn_ = nullptr;
    QPushButton* openTwitchBtn_ = nullptr;
    QPushButton* openYoutubeBtn_ = nullptr;
    QComboBox* postTarget_ = nullptr;
    QLineEdit* selfNameEdit_ = nullptr;
    QLabel* ytStatus_ = nullptr;
    QPushButton* ytLoginBtn_ = nullptr;
    QToolButton* ytMenuBtn_ = nullptr;
    QAction* testReadAction_ = nullptr;
    int testIndex_ = 0;
    int testSerial_ = 0;
    QLabel* twitchStatus_ = nullptr;
    QLineEdit* postEdit_ = nullptr;
    QPushButton* postBtn_ = nullptr;
    QString ttsError_;
    bool loadingSpeakers_ = false;
    bool posting_ = false;
    QString lastMineText_;
    QString lastMineShown_;
    qint64 lastMineShownAt_ = 0;
    qint64 lastMineAt_ = 0;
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

void EmitYoutubeComment(int gen, Comment c)
{
    GetGlobalService().RunInUIThread([gen, c = std::move(c)]() {
        if (g_dock && gen == g_ytGen)
            g_dock->AddComment(c);
    });
}

void EmitYoutubeStatus(int gen, QString text)
{
    GetGlobalService().RunInUIThread([gen, text]() {
        if (g_dock && gen == g_ytGen) {
            g_dock->SetYoutubeStatus(text);
            g_dock->UpdatePostEnabled();
        }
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
        if (g_dock && gen == g_twitchGen) {
            g_dock->SetTwitchStatus(text);
            g_dock->UpdatePostEnabled();
        }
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

void NicoliveAlert(const std::string& text)
{
    blog(LOG_INFO, TAG "alert: %s", text.c_str());
    if (g_dock)
        g_dock->Alert(QString::fromStdString(text));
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
