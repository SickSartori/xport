// The checks on a downloaded installer without the network: hash, signature and what is left on disk. With a signed
// release's files in XPORT_SIGNED_INSTALLER and XPORT_SIGNED_PROGRAM, and another publisher's signed program in
// XPORT_OTHER_SIGNED, their signatures are checked too (the workflow has none: skipped).
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "pc/update_install.h"
#include "test.h"

using namespace xport::pc;
namespace fs = std::filesystem;

static std::string read_all(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

int main() {
    CHECK(sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(sha256_hex("").empty());

    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    // A test program is not signed: no publisher, and nothing is "from the same publisher" as it, itself neither.
    CHECK(file_publisher(self).empty() && !same_publisher(self, self));
    CHECK(file_publisher("no such file").empty());

    const fs::path folder = fs::temp_directory_path() / "xport-test-update";
    fs::remove_all(folder);
    const std::string installer = "MZ not really an installer", name = "someport-1.0.0-windows-setup.exe";
    const std::string sums = sha256_hex(installer) + "  " + name;
    const char* why = nullptr;
    const auto yes = [](const fs::path&) { return true; };
    const auto no = [](const fs::path&) { return false; };
    const fs::path saved = save_installer(installer, sums, name, folder, yes, &why);
    CHECK(saved == folder / name && !why && read_all(saved) == installer);
    // Refused: the signature, the hash, or nothing downloaded. Nothing stays on disk.
    CHECK(save_installer(installer, sums, name, folder, no, &why).empty() && why && !fs::exists(saved));
    CHECK(save_installer(installer + "!", sums, name, folder, yes, &why).empty() && why && !fs::exists(saved));
    CHECK(save_installer("", sums, name, folder, yes, &why).empty() && why);
    CHECK(save_installer(installer, "", name, folder, yes, &why).empty() && why);
    CHECK(!fs::exists(saved));
    // A name that is not a plain file name is refused, even when listed and trusted.
    for (const std::string bad : {"", "..", "../x.exe", "a\\x.exe", "C:x.exe", "/x.exe"}) {
        CHECK(save_installer(installer, sha256_hex(installer) + "  " + bad, bad, folder, yes, &why).empty() && why);
    }
    CHECK(!fs::exists(folder.parent_path() / "x.exe"));

    const char* signed_installer = std::getenv("XPORT_SIGNED_INSTALLER");
    const char* signed_program = std::getenv("XPORT_SIGNED_PROGRAM");
    const char* other = std::getenv("XPORT_OTHER_SIGNED");
    if (signed_installer && signed_program && other) {
        CHECK(!file_publisher(signed_program).empty());
        CHECK(same_publisher(signed_installer, signed_program));
        CHECK(!file_publisher(other).empty() && !same_publisher(other, signed_program));
        CHECK(!same_publisher(self, signed_program));
        // One byte changed: Windows no longer accepts the signature.
        std::string changed = read_all(signed_installer);
        CHECK(changed.size() > 4096);
        changed[changed.size() / 2] ^= 1;
        const std::string tampered_sums = sha256_hex(changed) + "  " + name;
        const auto signed_like = [&](const fs::path& file) { return same_publisher(file, signed_program); };
        CHECK(save_installer(changed, tampered_sums, name, folder, signed_like, &why).empty() && why);
        // And the real one passes the whole chain.
        const std::string real = read_all(signed_installer);
        CHECK(save_installer(real, sha256_hex(real) + "  " + name, name, folder, signed_like, &why) == saved);
        std::printf("signed files checked\n");
    } else {
        std::printf("no signed files given: signatures not checked\n");
    }
    fs::remove_all(folder);
    return test_result();
}
