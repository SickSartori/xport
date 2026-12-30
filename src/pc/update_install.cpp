#include "pc/update_install.h"

#include <windows.h>
#include <bcrypt.h>
#include <softpub.h>
#include <wincrypt.h>
#include <winhttp.h>
#include <wintrust.h>

#include <cstdio>
#include <fstream>

#include "pc/update_check.h"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "wintrust.lib")

namespace xport::pc {

std::string https_get(const std::wstring& url, const wchar_t* agent, const wchar_t* headers, unsigned long* status,
                      const std::function<bool(uint64_t, uint64_t)>& progress) {
    std::string body;
    *status = 0;
    wchar_t host[256] = {}, path[2048] = {}, query[2048] = {};
    URL_COMPONENTS parts = {sizeof(parts)};
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 2048;
    parts.lpszExtraInfo = query;
    parts.dwExtraInfoLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS) return body;
    const std::wstring target = std::wstring(path) + query;
    HINTERNET session = WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
    // Five seconds to find the server and five to reach it: the launcher waits for the update check when the player starts
    // the game, and a network that drops the packets held it for 21 seconds (8 with this).
    if (session) WinHttpSetTimeouts(session, 5000, 5000, 30000, 30000);
    HINTERNET connection = session ? WinHttpConnect(session, host, parts.nPort, 0) : nullptr;
    HINTERNET request = connection ? WinHttpOpenRequest(connection, L"GET", target.c_str(), nullptr, nullptr, nullptr,
                                                        WINHTTP_FLAG_SECURE)
                                   : nullptr;
    DWORD answer = 0, size = sizeof(answer);
    if (request && WinHttpSendRequest(request, headers ? headers : WINHTTP_NO_ADDITIONAL_HEADERS,
                                      headers ? static_cast<DWORD>(-1) : 0, nullptr, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr) &&
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &answer, &size,
                            nullptr)) {
        *status = answer;
    }
    if (*status == 200) {
        DWORD length = 0, length_size = sizeof(length);  // 0 when the server does not say
        WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &length,
                            &length_size, nullptr);
        char buffer[16384];
        bool whole = false;
        for (;;) {
            DWORD read = 0;
            if (!WinHttpReadData(request, buffer, sizeof(buffer), &read)) break;
            if (!read) {
                whole = true;
                break;
            }
            body.append(buffer, read);
            if (progress && !progress(body.size(), length)) break;
        }
        if (!whole || (length && body.size() != length)) body.clear();
    }
    if (request) WinHttpCloseHandle(request);
    if (connection) WinHttpCloseHandle(connection);
    if (session) WinHttpCloseHandle(session);
    return body;
}

std::string sha256_hex(const std::string& data) {
    uint8_t digest[32] = {};
    if (data.empty() || BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                                   static_cast<ULONG>(data.size()), digest, sizeof(digest)) != 0) {
        return {};
    }
    std::string hex;
    char byte[3];
    for (uint8_t b : digest) {
        std::snprintf(byte, sizeof(byte), "%02x", b);
        hex += byte;
    }
    return hex;
}

std::wstring file_publisher(const std::filesystem::path& file) {
    WINTRUST_FILE_INFO info = {sizeof(info)};
    info.pcwszFilePath = file.c_str();
    WINTRUST_DATA data = {sizeof(data)};
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &info;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const HWND no_window = static_cast<HWND>(INVALID_HANDLE_VALUE);
    std::wstring publisher;
    if (WinVerifyTrust(no_window, &action, &data) == ERROR_SUCCESS) {
        CRYPT_PROVIDER_DATA* provider = WTHelperProvDataFromStateData(data.hWVTStateData);
        CRYPT_PROVIDER_SGNR* signer = provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
        CRYPT_PROVIDER_CERT* certificate = signer ? WTHelperGetProvCertFromChain(signer, 0) : nullptr;
        if (certificate && certificate->pCert) {
            DWORD form = CERT_X500_NAME_STR;
            wchar_t subject[512] = {}, issuer[512] = {};
            if (CertGetNameStringW(certificate->pCert, CERT_NAME_RDN_TYPE, 0, &form, subject, 512) > 1 &&
                CertGetNameStringW(certificate->pCert, CERT_NAME_RDN_TYPE, CERT_NAME_ISSUER_FLAG, &form, issuer, 512) > 1) {
                publisher = std::wstring(subject) + L" | " + issuer;
            }
        }
    }
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(no_window, &action, &data);
    return publisher;
}

bool same_publisher(const std::filesystem::path& file, const std::filesystem::path& program) {
    const std::wstring publisher = file_publisher(program);
    return !publisher.empty() && file_publisher(file) == publisher;
}

std::filesystem::path save_installer(const std::string& installer, const std::string& sums, const std::string& name,
                                     const std::filesystem::path& folder,
                                     const std::function<bool(const std::filesystem::path&)>& trusted,
                                     const char** why) {
    *why = nullptr;
    // A plain file name only: a separator, a drive or ".." would put the file outside the folder.
    if (name.empty() || name == "." || name == ".." || name.find_first_of("/\\:") != std::string::npos) {
        *why = "its name is not a plain file name";
        return {};
    }
    if (!sums_lists(sums, name, sha256_hex(installer))) {
        *why = installer.empty() || sums.empty() ? "not downloaded" : "its hash is not the one in SHA256SUMS";
        return {};
    }
    const std::filesystem::path file = folder / name;
    std::error_code ignored;
    std::filesystem::create_directories(folder, ignored);
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out.write(installer.data(), static_cast<std::streamsize>(installer.size()));
        if (!out.flush()) *why = "not saved";
    }
    if (!*why && !trusted(file)) *why = "its signature is not this program's publisher's";
    if (*why) {
        std::filesystem::remove(file, ignored);
        return {};
    }
    return file;
}

}  // namespace xport::pc
