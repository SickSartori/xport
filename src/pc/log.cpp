#include "pc/log.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <system_error>

namespace xport::pc {
namespace {

std::mutex g_mutex;
std::FILE* g_file = nullptr;
const ULONGLONG g_started = GetTickCount64();

// "[12:34]": minutes and seconds since the process started, so a report shows when something happened and how long
// the session ran.
void elapsed(char* text, size_t size) {
    const ULONGLONG seconds = (GetTickCount64() - g_started) / 1000;
    std::snprintf(text, size, "[%llu:%02llu]", seconds / 60, seconds % 60);
}

}  // namespace

// What became of the run before, from its log (now <port>.1.log): a report sent after a crash or a freeze comes from
// the next start, whose own log is clean. Its last stamp is how long it ran.
std::string previous_session(const std::filesystem::path& path) {
    std::ifstream file(path);
    if (!file) return {};
    std::string line, last, crash, freeze;
    bool ended = false;
    while (std::getline(file, line)) {
        if (line.empty()) continue;
        last = line;
        if (line.find("session: ended") != std::string::npos) ended = true;
        // Its own line about the run before it says "froze" or "crashed" too: not this run's.
        if (line.find("session: the one before") != std::string::npos) continue;
        if (line.find("unhandled exception") != std::string::npos && crash.empty()) crash = line;
        if (line.find("no new frame for") != std::string::npos || line.find("push buffer idle") != std::string::npos) {
            freeze = line;
        }
    }
    if (last.empty()) return {};
    const std::string ran = last[0] == '[' ? last.substr(1, last.find(']') - 1) : "an unknown time";
    std::string outcome;
    if (!crash.empty()) {
        outcome = "crashed: " + crash.substr(crash.find("unhandled exception"));
    } else if (!freeze.empty()) {
        outcome = "froze (" + freeze.substr(freeze[0] == '[' ? freeze.find(']') + 2 : 0) + ")" +
                  (ended ? ", then was closed" : " and was closed from outside");
    } else if (ended) {
        outcome = "ended normally";
    } else {
        outcome = "stopped without a word (closed from outside, the PC turned off, or a version that did not log its end)";
    }
    return "ran " + ran + ", " + outcome;
}


void rotate_log(const std::filesystem::path& path) {
    const auto older = [&](int age) {
        std::filesystem::path name = path;
        return name.replace_extension(std::to_wstring(age) + path.extension().wstring());
    };
    std::error_code ignored;  // a log that is missing or in use stays where it is
    std::filesystem::rename(older(1), older(2), ignored);
    std::filesystem::rename(path, older(1), ignored);
}

void log_open(const std::filesystem::path& path) {
    std::string previous;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_file) return;
        rotate_log(path);
        g_file = _wfopen(path.c_str(), L"w");
        std::filesystem::path before = path;
        previous = previous_session(before.replace_extension(L"1" + path.extension().wstring()));
    }
    if (!previous.empty()) log_line("session: the one before %s", previous.c_str());
}

const char* without_stamp(const char* line) {
    if (line[0] != '[') return line;
    const char* end = std::strstr(line, "] ");
    return end ? end + 2 : line;
}

void log_line(const char* format, ...) {
    char line[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    char stamp[24];
    elapsed(stamp, sizeof(stamp));

    std::lock_guard<std::mutex> lock(g_mutex);
    std::fprintf(stderr, "%s %s\n", stamp, line);
    if (g_file) {
        std::fprintf(g_file, "%s %s\n", stamp, line);
        std::fflush(g_file);
    }
}

void end_process(unsigned code) {
    log_line("session: ended, exit code %u", code);
    TerminateProcess(GetCurrentProcess(), code);
    for (;;) Sleep(INFINITE);  // TerminateProcess does not return for the current process
}

}  // namespace xport::pc
