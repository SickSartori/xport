#pragma once

#include <filesystem>
#include <string>

namespace xport::pc {

// Lines go to stderr and to the log file, flushed immediately: the process may die on the next instruction.
// The two runs before stay next to it: <port>.log becomes <port>.1.log, that one <port>.2.log.
void log_open(const std::filesystem::path& path);
void rotate_log(const std::filesystem::path& path);
void log_line(const char* format, ...);
// A log line without its leading "[12:34] " (the time since the start), for code that reads the log back.
const char* without_stamp(const char* line);
// What became of the run whose log is at `path` ("ran 12:34, froze (...) ..."), empty without one; log_open logs it.
std::string previous_session(const std::filesystem::path& path);

// Ends the process at once, every thread with it, like the Xbox's power button. ExitProcess would run the DLLs'
// detach code and static destructors first: under Wine while the game's threads still run on (one was left
// spinning on faults at 100%), and on Windows sometimes with a memory error in the log. Nothing is lost: the log is
// flushed line by line, settings and shaders are written when they change.
[[noreturn]] void end_process(unsigned code);

}  // namespace xport::pc
