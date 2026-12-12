#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

// ニコ生パネル・コメント用の小さな HTTP クライアント（Windows は WinHTTP）
namespace nicolive {

struct HttpResult {
    int status = 0;
    std::string body;
    std::string error;
};

struct HttpOptions {
    std::string method = "GET";
    std::vector<std::pair<std::string, std::string>> headers;
    const std::string* body = nullptr;
    int receiveTimeoutMs = 15000;
    // 指定すると、受け取ったデータを少しずつ渡す（body には溜めない）。false を返すと打ち切る
    std::function<bool(const char* data, size_t size)> onData;
};

HttpResult HttpFetch(const std::string& url, const HttpOptions& options);

// URL のクエリ用にパーセントエンコードする（UTF-8）
std::string UrlEncode(const std::string& s);

// Windows の DPAPI で暗号化してファイルに保存する／読み出す（このユーザーのこの PC でしか戻せない）
bool SaveProtectedFile(const std::string& path, const std::string& data);
std::string LoadProtectedFile(const std::string& path);

} // namespace nicolive
