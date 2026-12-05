#pragma once

// The launcher's update: HTTPS from GitHub, and the new installer checked before the player starts it. It is saved
// only if the release's SHA256SUMS lists its hash and Windows accepts its code signature as from the same publisher as
// the running program (tests/test_update_install.cpp). A build that is not signed installs nothing this way.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace xport::pc {

// A GET over HTTPS, redirects followed. The body only when the answer is 200 and arrived whole; *status is the answer,
// for the log. `progress` (received, expected or 0) stops the download by returning false.
std::string https_get(const std::wstring& url, const wchar_t* agent, const wchar_t* headers, unsigned long* status,
                      const std::function<bool(uint64_t, uint64_t)>& progress = nullptr);

// Lower case; empty for no data or when Windows cannot hash.
std::string sha256_hex(const std::string& data);

// Who signed a file: the signing certificate's subject and issuer, when Windows accepts the signature (the file
// unchanged, a trusted chain); empty otherwise. Not the key: a renewed certificate has a new one, and under the same
// names it still passes. Revocation is not asked for: that would contact the certificate's issuer, and the update talks
// to GitHub only.
std::wstring file_publisher(const std::filesystem::path& file);

// `file` is signed, and by the publisher who signed `program`.
bool same_publisher(const std::filesystem::path& file, const std::filesystem::path& program);

// Writes a downloaded installer to folder/name (a plain file name), only when `sums` (the release's SHA256SUMS) lists
// its hash under that name and `trusted` accepts the written file. Otherwise empty, nothing left behind, and *why says
// what failed.
std::filesystem::path save_installer(const std::string& installer, const std::string& sums, const std::string& name,
                                     const std::filesystem::path& folder,
                                     const std::function<bool(const std::filesystem::path&)>& trusted,
                                     const char** why);

}  // namespace xport::pc
