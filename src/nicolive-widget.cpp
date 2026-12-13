#include "pch.h"

#include "nicolive-widget.h"
#include "json.hpp"
#include "nicolive-http.h"
#include "nicolive-comments.h"

#include <QBoxLayout>
#include <QDateTime>
#include <QGraphicsDropShadowEffect>
#include <QInputDialog>
#include <QPointer>
#include <QDesktopServices>
#include <QUrl>
#include <QDialog>
#include <QCloseEvent>

#include "obs-browser-panel.h"
#include "push-widget.h"
#include "output-config.h"

#include <atomic>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

#include "util/platform.h"

#ifdef _WIN32
#include <Windows.h>
#include <winhttp.h>
#include <wincrypt.h>
#endif

// ニコ生の自動延長・次枠自動取得。
// N Air (https://github.com/n-air-app/n-air-app) が使っているニコ生の API に合わせている。
// 公開 API ではないので、ニコニコ側の変更で動かなくなる可能性がある。

namespace {

using json = nlohmann::json;

constexpr int64_t kMaxProgramSeconds = 24 * 60 * 60; // 1 番組の最大放送時間
constexpr int64_t kExtendBeforeSeconds = 5 * 60;     // 終了の何秒前に自動延長するか
constexpr int kExtendMinutes = 30;                   // 1 回の延長時間
constexpr int kPollIntervalMs = 30 * 1000;           // 番組状態を確認する間隔

const char* kLiveHost = "live2.nicovideo.jp";
const char* kSessionFile = "nicolive-session.bin";
const char* kSettingsFile = "nicolive-settings.json";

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

// user_session として使える文字だけかを確認する（ヘッダーへの改行混入を防ぐ）
bool IsValidSession(const std::string& s)
{
    if (s.empty() || s.size() > 512)
        return false;
    for (unsigned char c : s) {
        if (c <= 0x20 || c >= 0x7f || c == ';' || c == ',')
            return false;
    }
    return true;
}

using nicolive::HttpResult;

HttpResult HttpRequest(const char* method, const std::string& path, const std::string& session,
                       const std::string* jsonBody)
{
    nicolive::HttpOptions o;
    o.method = method;
    o.headers = {{"Cookie", "user_session=" + session},
                 {"X-Niconico-Session", session},
                 {"Accept", "application/json"}};
    if (jsonBody) {
        o.headers.push_back({"Content-Type", "application/json"});
        o.body = jsonBody;
    }
    return nicolive::HttpFetch(std::string("https://") + kLiveHost + path, o);
}

#ifdef _WIN32

// user_session は Windows の DPAPI で暗号化して保存する（このユーザーのこの PC でしか戻せない）
bool SaveSession(const std::string& s)
{
    DATA_BLOB in{(DWORD)s.size(), (BYTE*)s.data()};
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"obs-multi-rtmp nicolive", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                          &out))
        return false;
    EnsureConfigDir();
    bool ok = false;
    FILE* f = os_fopen(ConfigFilePath(kSessionFile).c_str(), "wb");
    if (f) {
        ok = fwrite(out.pbData, 1, out.cbData, f) == out.cbData;
        fclose(f);
    }
    LocalFree(out.pbData);
    return ok;
}

std::string LoadSession()
{
    FILE* f = os_fopen(ConfigFilePath(kSessionFile).c_str(), "rb");
    if (!f)
        return {};
    std::vector<BYTE> data;
    BYTE buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        data.insert(data.end(), buf, buf + n);
    fclose(f);
    if (data.empty())
        return {};

    DATA_BLOB in{(DWORD)data.size(), data.data()};
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
        return {};
    std::string s((const char*)out.pbData, out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return IsValidSession(s) ? s : std::string();
}

#else

bool SaveSession(const std::string&)
{
    return false;
}

std::string LoadSession()
{
    return {};
}

#endif

void DeleteSession()
{
    os_unlink(ConfigFilePath(kSessionFile).c_str());
}

// ---- 番組の状態を調べて、必要なら延長する（ワーカースレッドで実行） ----

struct PollResult {
    bool ok = false;
    bool authError = false;
    std::string error;
    std::string programId;
    std::string title;
    std::string status;
    std::string viewUri;
    int64_t beginAt = 0;
    int64_t endAt = 0;
    bool extendTried = false;
    int64_t extendTriedForEndAt = 0;
    bool extended = false;
    std::string extendError;
};

json ParseData(const HttpResult& r)
{
    auto j = json::parse(r.body, nullptr, false);
    if (j.is_discarded() || !j.is_object())
        return json();
    auto it = j.find("data");
    if (it == j.end())
        return json();
    return *it;
}

std::string GetStr(const json& j, const char* key)
{
    auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string();
}

int64_t GetInt(const json& j, const char* key)
{
    auto it = j.find(key);
    return (it != j.end() && it->is_number()) ? it->get<int64_t>() : 0;
}

bool IsAuthError(int status)
{
    return status == 401 || status == 403;
}

// 延長を 1 回実行する。成功したら新しい終了時刻を返す
bool ExtendProgram(const std::string& session, const std::string& programId, int64_t& newEndAt, std::string& error)
{
    std::string body = json{{"minutes", kExtendMinutes}}.dump();
    auto r = HttpRequest("POST", "/watch/" + programId + "/extension", session, &body);
    if (!r.error.empty()) {
        error = r.error;
        return false;
    }
    if (r.status < 200 || r.status >= 300) {
        error = "HTTP " + std::to_string(r.status);
        return false;
    }
    newEndAt = GetInt(ParseData(r), "end_time");
    return true;
}

PollResult DoPoll(const std::string& session, bool autoExtend, int64_t lastTriedEndAt)
{
    PollResult pr;

    auto onair = HttpRequest("GET", "/unama/tool/v2/onairs/user", session, nullptr);
    if (!onair.error.empty()) {
        pr.error = onair.error;
        return pr;
    }
    if (IsAuthError(onair.status)) {
        pr.authError = true;
        return pr;
    }
    if (onair.status == 404) { // 放送中・予約中の番組なし
        pr.ok = true;
        return pr;
    }
    if (onair.status < 200 || onair.status >= 300) {
        pr.error = "HTTP " + std::to_string(onair.status);
        return pr;
    }

    pr.programId = GetStr(ParseData(onair), "programId");
    if (pr.programId.empty()) {
        pr.ok = true;
        return pr;
    }

    auto info = HttpRequest("GET", "/watch/" + pr.programId + "/programinfo", session, nullptr);
    if (!info.error.empty()) {
        pr.error = info.error;
        return pr;
    }
    if (IsAuthError(info.status)) {
        pr.authError = true;
        return pr;
    }
    if (info.status < 200 || info.status >= 300) {
        pr.error = "HTTP " + std::to_string(info.status);
        return pr;
    }

    auto data = ParseData(info);
    pr.title = GetStr(data, "title");
    pr.status = GetStr(data, "status");
    pr.beginAt = GetInt(data, "beginAt");
    pr.endAt = GetInt(data, "endAt");
    auto rooms = data.find("rooms");
    if (rooms != data.end() && rooms->is_array() && !rooms->empty() && rooms->at(0).is_object())
        pr.viewUri = GetStr(rooms->at(0), "viewUri");
    pr.ok = true;

    const int64_t now = (int64_t)time(nullptr);
    const bool extendable = pr.status == "onAir" && pr.endAt > 0 && pr.endAt - pr.beginAt < kMaxProgramSeconds;
    if (autoExtend && extendable && pr.endAt - now <= kExtendBeforeSeconds && pr.endAt != lastTriedEndAt) {
        pr.extendTried = true;
        pr.extendTriedForEndAt = pr.endAt;
        int64_t newEnd = 0;
        if (ExtendProgram(session, pr.programId, newEnd, pr.extendError)) {
            pr.extended = true;
            if (newEnd > 0)
                pr.endAt = newEnd;
        }
    }
    return pr;
}

// ---- 設定（スイッチの ON/OFF） ----

struct Settings {
    bool autoExtend = false;
    bool autoNext = false;
    bool linkNico = true;       // 番組の開始・終了とニコ生への送信を連動する
    std::string nicoTargetId;  // ニコ生の配信先（空なら名前から自動で探す）
};

Settings LoadSettings()
{
    Settings s;
    char* text = os_quick_read_utf8_file(ConfigFilePath(kSettingsFile).c_str());
    if (text) {
        auto j = json::parse(text, nullptr, false);
        bfree(text);
        if (j.is_object()) {
            s.autoExtend = j.value("autoExtend", false);
            s.autoNext = j.value("autoNext", false);
            s.linkNico = j.value("linkNico", true);
            s.nicoTargetId = j.value("nicoTargetId", "");
        }
    }
    return s;
}

void SaveSettings(const Settings& s)
{
    EnsureConfigDir();
    std::string text = json{{"autoExtend", s.autoExtend},
                             {"autoNext", s.autoNext},
                             {"linkNico", s.linkNico},
                             {"nicoTargetId", s.nicoTargetId}}.dump(2);
    os_quick_write_utf8_file(ConfigFilePath(kSettingsFile).c_str(), text.c_str(), text.size(), false);
}

// ---- 見た目 ----

void StyleToggle(QPushButton* btn)
{
    btn->setCheckable(true);
    btn->setStyleSheet("QPushButton { border-radius: 6px; padding: 4px 10px; font-weight: bold;"
                       "  background-color: #2b2d3a; color: #8a8fa8; border: 1px solid #44475a; }"
                       "QPushButton:hover { color: #ff79c6; border: 1px solid #ff79c6; }"
                       "QPushButton:checked { background-color: #ff79c6; color: #1a1b26; border: 1px solid #ff8fd6; }"
                       "QPushButton:checked:hover { background-color: #ff8fd6; border: 1px solid #ffd0ec; }"
                       "QPushButton:disabled { color: #55586a; border: 1px dashed #44475a; }");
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

QString FormatRemain(int64_t seconds)
{
    if (seconds < 0)
        seconds = 0;
    return QString("%1:%2:%3")
        .arg(seconds / 3600, 2, 10, QChar('0'))
        .arg((seconds / 60) % 60, 2, 10, QChar('0'))
        .arg(seconds % 60, 2, 10, QChar('0'));
}

QString FormatClock(int64_t epoch)
{
    return QDateTime::fromSecsSinceEpoch(epoch).toString("HH:mm");
}

// ---- OBS の中のブラウザで番組作成・編集ページを開く ----

QCef* GetCef()
{
    static QCef* cef = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        cef = obs_browser_init_panel_lite();
        if (cef && !cef->init_browser())
            cef = nullptr;
        if (cef)
            cef->wait_for_browser_init();
    }
    return cef;
}

QCefCookieManager* GetCookieManager(QCef* cef)
{
    // ログイン状態はこのプラグイン専用の保存場所に残る（一度ログインすれば次からは不要）
    static QCefCookieManager* manager = nullptr;
    if (!manager && cef)
        manager = cef->create_cookie_manager("obs-multi-rtmp_nicolive", true);
    return manager;
}

class NicoBrowserDialog : public QDialog {
public:
    NicoBrowserDialog(QWidget* parent, QCef* cef, const QString& title, const std::string& url) : QDialog(parent)
    {
        setWindowTitle(title);
        setAttribute(Qt::WA_DeleteOnClose);
        resize(960, 860);
        auto layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        browser_ = cef->create_widget(this, url, GetCookieManager(cef));
        layout->addWidget(browser_, 1);
        auto closeBtn = new QPushButton(U("閉じる"), this);
        layout->addWidget(closeBtn);
        connect(closeBtn, &QPushButton::clicked, this, [this]() { close(); });
    }

protected:
    void closeEvent(QCloseEvent* event) override
    {
        if (browser_) {
            browser_->closeBrowser();
            browser_ = nullptr;
        }
        QDialog::closeEvent(event);
    }

private:
    QCefWidget* browser_ = nullptr;
};

// 開くときに一覧を読み直すコンボボックス
class RefreshingComboBox : public QComboBox {
public:
    explicit RefreshingComboBox(QWidget* parent) : QComboBox(parent) {}
    std::function<void()> onBeforePopup;

    void showPopup() override
    {
        if (onBeforePopup)
            onBeforePopup();
        QComboBox::showPopup();
    }
};

// ---- パネル本体 ----

class NicoliveWidget : public QGroupBox {
public:
    NicoliveWidget(QWidget* parent, std::function<std::list<PushWidget*>()> getTargets)
        : QGroupBox(U("ニコ生"), parent), getTargets_(std::move(getTargets))
    {
        settings_ = LoadSettings();
        session_ = LoadSession();

        auto layout = new QVBoxLayout(this);

        programLabel_ = new QLabel(this);
        programLabel_->setWordWrap(true);
        layout->addWidget(programLabel_);

        timeLabel_ = new QLabel(this);
        layout->addWidget(timeLabel_);

        statusLabel_ = new QLabel(this);
        statusLabel_->setWordWrap(true);
        statusLabel_->setStyleSheet("color: #a9b1d6;");
        layout->addWidget(statusLabel_);

        auto toggles = new QHBoxLayout();
        autoExtendBtn_ = new QPushButton(this);
        StyleToggle(autoExtendBtn_);
        autoExtendBtn_->setToolTip(U("放送終了の5分前になったら、自動で30分延長します（最大24時間まで）"));
        toggles->addWidget(autoExtendBtn_);

        autoNextBtn_ = new QPushButton(this);
        StyleToggle(autoNextBtn_);
        autoNextBtn_->setEnabled(false);
        autoNextBtn_->setToolTip(U("次枠の自動取得は準備中です"));
        toggles->addWidget(autoNextBtn_);
        layout->addLayout(toggles);

        auto buttons = new QHBoxLayout();
        extendNowBtn_ = new QPushButton(U("今すぐ30分延長"), this);
        buttons->addWidget(extendNowBtn_);
        loginBtn_ = new QPushButton(this);
        buttons->addWidget(loginBtn_);
        layout->addLayout(buttons);

        auto programRow = new QHBoxLayout();
        createBtn_ = new QPushButton(U("番組作成"), this);
        createBtn_->setToolTip(U("ニコ生の番組作成ページをブラウザで開きます"));
        programRow->addWidget(createBtn_);
        editBtn_ = new QPushButton(U("番組編集"), this);
        editBtn_->setToolTip(U("今の番組の編集ページをブラウザで開きます"));
        programRow->addWidget(editBtn_);
        startBtn_ = new QPushButton(U("番組開始"), this);
        startBtn_->setToolTip(U("テスト中の番組を放送開始します（確認が出ます）"));
        programRow->addWidget(startBtn_);
        layout->addLayout(programRow);

        endBtn_ = new QPushButton(U("番組を終了"), this);
        endBtn_->setToolTip(U("ニコ生の番組を終了します（確認が出ます）"));
        endBtn_->setStyleSheet("QPushButton { color: #ff6b6b; border: 1px solid #a04848; border-radius: 6px; padding: 4px 10px; }"
                               "QPushButton:hover { background-color: #3a1f24; border: 1px solid #ff6b6b; }"
                               "QPushButton:disabled { color: #55586a; border: 1px solid #44475a; }");
        layout->addWidget(endBtn_);

        auto linkRow = new QHBoxLayout();
        linkBox_ = new QCheckBox(U("送信と連動"), this);
        linkBox_->setToolTip(U("番組開始でニコ生への送信を ON、番組終了で OFF にします"));
        linkRow->addWidget(linkBox_);
        targetBox_ = new RefreshingComboBox(this);
        targetBox_->setToolTip(U("ニコ生の配信先（同時配信の中から選びます）"));
        targetBox_->onBeforePopup = [this]() { RefreshTargets(); };
        linkRow->addWidget(targetBox_, 1);
        layout->addLayout(linkRow);
        linkBox_->setChecked(settings_.linkNico);
        connect(linkBox_, &QCheckBox::toggled, this, [this](bool on) {
            settings_.linkNico = on;
            SaveSettings(settings_);
        });
        connect(targetBox_, qOverload<int>(&QComboBox::activated), this, [this](int index) {
            settings_.nicoTargetId = targetBox_->itemData(index).toString().toStdString();
            SaveSettings(settings_);
        });
        QTimer::singleShot(1000, this, [this]() { RefreshTargets(); });

        autoExtendBtn_->setChecked(settings_.autoExtend);
        autoNextBtn_->setChecked(settings_.autoNext);
        UpdateToggleTexts();

        connect(autoExtendBtn_, &QPushButton::toggled, this, [this](bool on) {
            settings_.autoExtend = on;
            SaveSettings(settings_);
            UpdateToggleTexts();
            if (on)
                Poll();
        });
        connect(autoNextBtn_, &QPushButton::toggled, this, [this](bool on) {
            settings_.autoNext = on;
            SaveSettings(settings_);
            UpdateToggleTexts();
        });
        connect(extendNowBtn_, &QPushButton::clicked, this, [this]() { ExtendNow(); });
        connect(endBtn_, &QPushButton::clicked, this, [this]() { EndProgram(); });
        connect(createBtn_, &QPushButton::clicked, this, [this]() {
            OpenNicoPage(U("ニコ生 番組作成"), "https://live.nicovideo.jp/create", true);
        });
        connect(editBtn_, &QPushButton::clicked, this, [this]() {
            if (!programId_.empty())
                OpenNicoPage(U("ニコ生 番組編集"), "https://live.nicovideo.jp/edit/" + programId_, false);
        });
        connect(startBtn_, &QPushButton::clicked, this, [this]() { StartProgram(); });
        connect(loginBtn_, &QPushButton::clicked, this, [this]() { EditSession(); });

        connect(&pollTimer_, &QTimer::timeout, this, [this]() { Poll(); });
        pollTimer_.start(kPollIntervalMs);
        connect(&tickTimer_, &QTimer::timeout, this, [this]() { UpdateTime(); });
        tickTimer_.start(1000);

        UpdateView();
        Poll();
    }

private:
    void UpdateToggleTexts()
    {
        autoExtendBtn_->setText(U(autoExtendBtn_->isChecked() ? "自動延長 ON" : "自動延長 OFF"));
        ApplyGlow(autoExtendBtn_, autoExtendBtn_->isChecked());
        autoNextBtn_->setText(U("次枠 準備中"));
    }

    void UpdateView()
    {
        loginBtn_->setText(U(session_.empty() ? "ログイン設定" : "ログイン再設定"));
        if (session_.empty()) {
            programLabel_->setText(U("番組：—"));
            statusLabel_->setText(U("「ログイン設定」からニコニコのログイン情報を入れてください"));
        } else if (programId_.empty()) {
            programLabel_->setText(U("番組：放送中の番組はありません"));
        } else {
            QString st = status_ == "onAir" ? U("放送中") : status_ == "test" ? U("テスト中")
                                          : status_ == "reserved"           ? U("予約中")
                                          : status_ == "end"                ? U("終了")
                                                                            : QString::fromStdString(status_);
            programLabel_->setText(U("番組：") + QString::fromStdString(programId_) + U("（") + st + U("）\n") +
                                   QString::fromUtf8(title_.c_str()));
        }
        extendNowBtn_->setEnabled(!session_.empty() && status_ == "onAir" && !busy_);
        endBtn_->setEnabled(!session_.empty() && (status_ == "onAir" || status_ == "test") && !busy_);
        editBtn_->setEnabled(!programId_.empty() && status_ != "end");
        startBtn_->setEnabled(!session_.empty() && status_ == "test" && !busy_);
        UpdateTime();
    }

    void UpdateTime()
    {
        if (status_ != "onAir" || endAt_ <= 0) {
            timeLabel_->setText(U("残り時間：—"));
            return;
        }
        int64_t remain = endAt_ - (int64_t)time(nullptr);
        timeLabel_->setText(U("残り時間：") + FormatRemain(remain) + U("（") + FormatClock(endAt_) + U(" 終了）"));
    }

    void SetStatus(const QString& text, bool isError = false)
    {
        statusLabel_->setText(text);
        statusIsError_ = isError;
    }

    void Poll()
    {
        if (session_.empty() || busy_)
            return;
        busy_ = true;
        QPointer<NicoliveWidget> self(this);
        std::thread([self, session = session_, autoExtend = settings_.autoExtend, lastTried = lastTriedEndAt_]() {
            PollResult pr = DoPoll(session, autoExtend, lastTried);
            GetGlobalService().RunInUIThread([self, pr]() {
                if (self)
                    self->OnPollResult(pr);
            });
        }).detach();
    }

    // 番組作成・編集ページを OBS の中で開く（開けないときは普段のブラウザで開く）
    void OpenNicoPage(const QString& title, const std::string& url, bool creating)
    {
        if (pageDialog_) {
            pageDialog_->raise();
            pageDialog_->activateWindow();
            return;
        }
        QCef* cef = GetCef();
        if (!cef) {
            QDesktopServices::openUrl(QUrl(QString::fromStdString(url)));
            return;
        }
        auto dialog = new NicoBrowserDialog(this, cef, title, url);
        pageDialog_ = dialog;
        creating_ = creating;
        programIdBeforeCreate_ = programId_;
        // 開いている間は番組の確認を早めて、作成・編集を早く反映する
        pollTimer_.setInterval(5000);
        connect(dialog, &QObject::destroyed, this, [this]() {
            creating_ = false;
            pollTimer_.setInterval(kPollIntervalMs);
            Poll();
        });
        dialog->show();
    }

    void OnPollResult(const PollResult& pr)
    {
        busy_ = false;
        if (pr.authError) {
            SetStatus(U("ログイン情報が無効か、期限が切れています。「ログイン再設定」から入れ直してください"), true);
            UpdateView();
            return;
        }
        if (!pr.ok) {
            SetStatus(U("番組の確認に失敗しました：") + QString::fromStdString(pr.error), true);
            UpdateView();
            return;
        }

        // 作成ページで新しい番組ができたら、ページを自動で閉じる
        if (creating_ && pageDialog_ && !pr.programId.empty() && pr.programId != programIdBeforeCreate_) {
            creating_ = false;
            SetStatus(U("番組を作成しました：") + QString::fromStdString(pr.programId));
            pageDialog_->close();
        }
        // 番組が（時間切れなどで）終わったら、知らせて、連動 ON なら送信も止める
        if (status_ == "onAir" && !programId_.empty() &&
            (pr.programId != programId_ || pr.status == "end")) {
            NicoliveAlert("ニコ生の番組が終了しました");
            StopNicoTargetIfLinked();
        }
        programId_ = pr.programId;
        title_ = pr.title;
        if (pr.status == "onAir" || pr.status == "test")
            NicoliveCommentsSetProgram(pr.programId, pr.viewUri, session_);
        else
            NicoliveCommentsSetProgram(std::string(), std::string(), std::string());
        status_ = pr.status;
        beginAt_ = pr.beginAt;
        endAt_ = pr.endAt;

        if (pr.extendTried) {
            lastTriedEndAt_ = pr.extendTriedForEndAt;
            if (pr.extended) {
                SetStatus(U("自動延長しました（") + FormatClock(endAt_) + U(" まで）"));
                blog(LOG_INFO, TAG "nicolive: auto extended %s", programId_.c_str());
            } else {
                SetStatus(U("自動延長に失敗しました：") + QString::fromStdString(pr.extendError));
                blog(LOG_WARNING, TAG "nicolive: auto extend failed %s: %s", programId_.c_str(),
                     pr.extendError.c_str());
            }
        } else if (statusIsError_) {
            SetStatus(QString());
        }
        UpdateView();
    }

    void StartProgram()
    {
        if (session_.empty() || programId_.empty() || busy_ || status_ != "test")
            return;
        const QString question = U("ニコ生の番組を放送開始しますか？\n\n") + QString::fromStdString(programId_) + U("\n") +
                                 QString::fromUtf8(title_.c_str()) +
                                 (settings_.linkNico ? U("\n\n※ ニコ生への送信も自動で ON にします。")
                                                     : U("\n\n※ 同時配信のニコ生への送信が ON になっているか確認してください。"));
        if (QMessageBox::question(this, U("番組開始"), question, QMessageBox::Yes | QMessageBox::No,
                                  QMessageBox::No) != QMessageBox::Yes)
            return;
        busy_ = true;
        UpdateView();

        // 連動 ON なら、先にニコ生への送信を始めて、映像が届くのを少し待ってから放送開始する
        PushWidget* target = settings_.linkNico ? FindNicoTarget() : nullptr;
        if (target && !target->IsBusy()) {
            target->StartStreaming();
            SetStatus(U("ニコ生への送信を始めました。5秒後に放送を開始します…"));
            QTimer::singleShot(5000, this, [this]() { DoStartProgram(); });
            return;
        }
        if (settings_.linkNico && !target)
            SetStatus(U("ニコ生の配信先が見つからないので、送信は連動しません"), true);
        DoStartProgram();
    }

    void DoStartProgram()
    {
        QPointer<NicoliveWidget> self(this);
        std::thread([self, session = session_, programId = programId_]() {
            std::string body = json{{"state", "on_air"}}.dump();
            auto r = HttpRequest("PUT", "/watch/" + programId + "/segment", session, &body);
            bool ok = r.error.empty() && r.status >= 200 && r.status < 300;
            std::string why = !r.error.empty() ? r.error : "HTTP " + std::to_string(r.status);
            GetGlobalService().RunInUIThread([self, ok, why]() {
                if (!self)
                    return;
                self->busy_ = false;
                if (ok) {
                    self->SetStatus(U("放送を開始しました"));
                    blog(LOG_INFO, TAG "nicolive: program started by user");
                } else {
                    self->SetStatus(U("放送を開始できませんでした：") + QString::fromStdString(why), true);
                }
                self->UpdateView();
                self->Poll();
            });
        }).detach();
    }

    void EndProgram()
    {
        if (session_.empty() || programId_.empty() || busy_)
            return;
        const QString question = U("ニコ生の番組を終了しますか？\n\n") + QString::fromStdString(programId_) + U("\n") +
                                 QString::fromUtf8(title_.c_str()) +
                                 (settings_.linkNico ? U("\n\n※ ニコ生への送信も自動で OFF にします（他の配信先はそのまま）。")
                                                     : U("\n\n※ 同時配信の送信は止まりません。必要なら別に停止してください。"));
        if (QMessageBox::question(this, U("番組を終了"), question, QMessageBox::Yes | QMessageBox::No,
                                  QMessageBox::No) != QMessageBox::Yes)
            return;
        busy_ = true;
        UpdateView();
        QPointer<NicoliveWidget> self(this);
        std::thread([self, session = session_, programId = programId_]() {
            std::string body = json{{"state", "end"}}.dump();
            auto r = HttpRequest("PUT", "/watch/" + programId + "/segment", session, &body);
            bool ok = r.error.empty() && r.status >= 200 && r.status < 300;
            std::string why = !r.error.empty() ? r.error : "HTTP " + std::to_string(r.status);
            GetGlobalService().RunInUIThread([self, ok, why]() {
                if (!self)
                    return;
                self->busy_ = false;
                if (ok) {
                    self->SetStatus(U("番組を終了しました"));
                    self->StopNicoTargetIfLinked();
                    blog(LOG_INFO, TAG "nicolive: program ended by user");
                } else {
                    self->SetStatus(U("番組を終了できませんでした：") + QString::fromStdString(why), true);
                }
                self->UpdateView();
                self->Poll();
            });
        }).detach();
    }

    void ExtendNow()
    {
        if (session_.empty() || programId_.empty() || busy_)
            return;
        busy_ = true;
        extendNowBtn_->setEnabled(false);
        QPointer<NicoliveWidget> self(this);
        std::thread([self, session = session_, programId = programId_]() {
            int64_t newEnd = 0;
            std::string error;
            bool ok = ExtendProgram(session, programId, newEnd, error);
            GetGlobalService().RunInUIThread([self, ok, newEnd, error]() {
                if (!self)
                    return;
                self->busy_ = false;
                if (ok) {
                    if (newEnd > 0)
                        self->endAt_ = newEnd;
                    self->SetStatus(U("30分延長しました（") + FormatClock(self->endAt_) + U(" まで）"));
                } else {
                    self->SetStatus(U("延長に失敗しました：") + QString::fromStdString(error));
                }
                self->UpdateView();
            });
        }).detach();
    }

    void EditSession()
    {
        bool ok = false;
        QString text = QInputDialog::getText(
            this, U("ニコ生のログイン情報"),
            U("ブラウザでニコニコにログインした状態の Cookie「user_session」の値を貼り付けてください。\n"
              "この値はパスワードと同じくらい大事なものです。他の人には絶対に見せないでください。\n"
              "（空のまま OK を押すと、保存済みの値を消します）"),
            QLineEdit::Password, QString(), &ok);
        if (!ok)
            return;

        std::string value = text.trimmed().toStdString();
        if (value.rfind("user_session=", 0) == 0)
            value = value.substr(strlen("user_session="));

        if (value.empty()) {
            DeleteSession();
            NicoliveCommentsSetProgram(std::string(), std::string(), std::string());
            session_.clear();
            programId_.clear();
            status_.clear();
            SetStatus(U("ログイン情報を消しました"));
            UpdateView();
            return;
        }
        if (!IsValidSession(value)) {
            SetStatus(U("貼り付けた値の形式が正しくないようです"));
            return;
        }
        if (!SaveSession(value)) {
            SetStatus(U("ログイン情報を保存できませんでした"));
            return;
        }
        session_ = value;
        lastTriedEndAt_ = 0;
        SetStatus(U("ログイン情報を保存しました。番組を確認しています…"), true);
        UpdateView();
        Poll();
    }

    Settings settings_;
    std::string session_;
    std::string programId_;
    std::string title_;
    std::string status_;
    int64_t beginAt_ = 0;
    int64_t endAt_ = 0;
    int64_t lastTriedEndAt_ = 0;
    bool busy_ = false;
    bool statusIsError_ = false;

    QLabel* programLabel_ = nullptr;
    QLabel* timeLabel_ = nullptr;
    QLabel* statusLabel_ = nullptr;
    QPushButton* autoExtendBtn_ = nullptr;
    QPushButton* autoNextBtn_ = nullptr;
    QPushButton* extendNowBtn_ = nullptr;
    QPushButton* endBtn_ = nullptr;
    QPushButton* createBtn_ = nullptr;
    QPushButton* editBtn_ = nullptr;
    QPushButton* startBtn_ = nullptr;
    QPushButton* loginBtn_ = nullptr;
    // ---- 同時配信との連動 ----

    void RefreshTargets()
    {
        if (!getTargets_)
            return;
        targetBox_->blockSignals(true);
        targetBox_->clear();
        targetBox_->addItem(U("自動（名前に nico / ニコ を含む配信先）"), QString());
        int select = 0;
        for (auto w : getTargets_()) {
            auto cfg = w ? w->GetTargetConfig() : nullptr;
            if (!cfg)
                continue;
            targetBox_->addItem(QString::fromStdString(cfg->name), QString::fromStdString(w->GetTargetId()));
            if (w->GetTargetId() == settings_.nicoTargetId)
                select = targetBox_->count() - 1;
        }
        targetBox_->setCurrentIndex(select);
        targetBox_->blockSignals(false);
    }

    PushWidget* FindNicoTarget()
    {
        if (!getTargets_)
            return nullptr;
        auto targets = getTargets_();
        if (!settings_.nicoTargetId.empty()) {
            for (auto w : targets) {
                if (w && w->GetTargetId() == settings_.nicoTargetId)
                    return w;
            }
        }
        for (auto w : targets) {
            auto cfg = w ? w->GetTargetConfig() : nullptr;
            if (!cfg)
                continue;
            QString name = QString::fromStdString(cfg->name).toLower();
            if (name.contains(U("nico")) || name.contains(U("ニコ")))
                return w;
        }
        return nullptr;
    }

    void StopNicoTargetIfLinked()
    {
        if (!settings_.linkNico)
            return;
        PushWidget* target = FindNicoTarget();
        if (target && target->IsBusy()) {
            target->StopStreaming();
            SetStatus(statusLabel_->text() + U("（ニコ生への送信も止めました）"));
        }
    }

    std::function<std::list<PushWidget*>()> getTargets_;
    QCheckBox* linkBox_ = nullptr;
    RefreshingComboBox* targetBox_ = nullptr;
    QTimer pollTimer_;
    QPointer<QDialog> pageDialog_;
    bool creating_ = false;
    std::string programIdBeforeCreate_;
    QTimer tickTimer_;
};

} // namespace

QWidget* CreateNicoliveWidget(QWidget* parent, std::function<std::list<PushWidget*>()> getTargets)
{
    return new NicoliveWidget(parent, std::move(getTargets));
}
