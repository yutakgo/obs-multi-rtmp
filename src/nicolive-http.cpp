#include "nicolive-http.h"

#ifdef _WIN32
#include <Windows.h>
#include <winhttp.h>
#endif

namespace nicolive {

std::string UrlEncode(const std::string& s)
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            out += (char)c;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

#ifdef _WIN32

static std::wstring ToWide(const std::string& s)
{
    if (s.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

HttpResult HttpFetch(const std::string& url, const HttpOptions& options)
{
    HttpResult r;

    std::wstring wurl = ToWide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    uc.dwSchemeLength = (DWORD)-1;
    if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0, &uc)) {
        r.error = "bad url";
        return r;
    }
    std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength > 0)
        path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    if (path.empty())
        path = L"/";
    const bool secure = uc.nScheme == INTERNET_SCHEME_HTTPS;

    HINTERNET hs = WinHttpOpen(L"obs-multi-rtmp-nicolive/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hs) {
        r.error = "WinHttpOpen failed";
        return r;
    }
    WinHttpSetTimeouts(hs, 10000, 10000, 15000, options.receiveTimeoutMs);

    HINTERNET hc = WinHttpConnect(hs, host.c_str(), uc.nPort, 0);
    HINTERNET hr = hc ? WinHttpOpenRequest(hc, ToWide(options.method).c_str(), path.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           secure ? WINHTTP_FLAG_SECURE : 0)
                      : nullptr;
    if (!hr) {
        r.error = "connect failed (" + std::to_string(GetLastError()) + ")";
        if (hc)
            WinHttpCloseHandle(hc);
        WinHttpCloseHandle(hs);
        return r;
    }

    std::string headers;
    for (auto& h : options.headers)
        headers += h.first + ": " + h.second + "\r\n";
    std::wstring wh = ToWide(headers);

    const std::string* body = options.body;
    DWORD bodyLen = body ? (DWORD)body->size() : 0;
    BOOL ok = WinHttpSendRequest(hr, wh.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : wh.c_str(),
                                 wh.empty() ? 0 : (DWORD)-1L, body ? (LPVOID)body->data() : WINHTTP_NO_REQUEST_DATA,
                                 bodyLen, bodyLen, 0);
    if (ok)
        ok = WinHttpReceiveResponse(hr, nullptr);

    if (ok) {
        DWORD code = 0, size = sizeof(code);
        WinHttpQueryHeaders(hr, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &code, &size, WINHTTP_NO_HEADER_INDEX);
        r.status = (int)code;
        const bool streaming = options.onData && code >= 200 && code < 300;
        std::string buf;
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hr, &avail)) {
                if (streaming)
                    r.error = "read failed (" + std::to_string(GetLastError()) + ")";
                break;
            }
            if (avail == 0)
                break;
            buf.resize(avail);
            DWORD read = 0;
            if (!WinHttpReadData(hr, buf.data(), avail, &read))
                break;
            if (streaming) {
                if (!options.onData(buf.data(), read))
                    break;
            } else {
                r.body.append(buf.data(), read);
            }
        }
    } else {
        r.error = "request failed (" + std::to_string(GetLastError()) + ")";
    }

    WinHttpCloseHandle(hr);
    WinHttpCloseHandle(hc);
    WinHttpCloseHandle(hs);
    return r;
}

#else

HttpResult HttpFetch(const std::string&, const HttpOptions&)
{
    HttpResult r;
    r.error = "this OS is not supported yet";
    return r;
}

#endif

} // namespace nicolive
