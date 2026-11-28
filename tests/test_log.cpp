// The log of this run and of the two before it: older ones go, nothing else moves.

#include "pc/log.h"
#include "pc/port.h"
#include "test.h"

using namespace xport::pc;

int main() {
    TemporaryFolder folder(XPORT_NAME "_test_log");
    const auto log = folder.path / XPORT_NAME ".log", one = folder.path / XPORT_NAME ".1.log", two = folder.path / XPORT_NAME ".2.log";

    rotate_log(log);  // the first start: nothing to move
    CHECK(!std::filesystem::exists(log) && !std::filesystem::exists(one) && !std::filesystem::exists(two));

    write_file(log, std::string("first"));
    rotate_log(log);
    CHECK(!std::filesystem::exists(log));
    CHECK(read_file(one) == "first");
    CHECK(!std::filesystem::exists(two));

    write_file(log, std::string("second"));
    rotate_log(log);
    CHECK(read_file(one) == "second");
    CHECK(read_file(two) == "first");

    write_file(log, std::string("third"));
    rotate_log(log);
    CHECK(read_file(one) == "third");
    CHECK(read_file(two) == "second");  // the first is gone
    CHECK(std::distance(std::filesystem::directory_iterator(folder.path), std::filesystem::directory_iterator()) == 2);

    // The next start says what became of the run before: here it froze and was closed from outside after 12:34.
    write_file(log, std::string("[0:01] host: a PC\n[12:20] no new frame for 8 s: thread 1 waits\n[12:34] audio: fine\n"));
    log_open(log);
    log_line("next");
    const std::string opened = read_file(log);
    CHECK(opened.find("session: the one before ran 12:34, froze (no new frame for 8 s: thread 1 waits) and was closed "
                      "from outside") != std::string::npos);
    CHECK(opened.find("] next") != std::string::npos);
    // A run whose own first line tells of a freeze in the run before it (issue 29's log): that run ended normally.
    const auto earlier = folder.path / "earlier.log";
    write_file(earlier, std::string("[0:00] session: the one before ran 0:07, froze (no new frame for 8 s: 30 Xbox threads) "
                                    "and was closed from outside\n[6:05] audio: fine\n[6:06] session: ended, exit code 0\n"));
    CHECK(previous_session(earlier) == "ran 6:06, ended normally");
    write_file(earlier, std::string("[0:00] session: the one before ran 1:00, ended normally\n[2:00] unhandled exception "
                                    "C0000005 at 0042D3B6 (in the game's code)\n[2:00]   eax=1\n"));
    CHECK(previous_session(earlier) == "ran 2:00, crashed: unhandled exception C0000005 at 0042D3B6 (in the game's code)");
    CHECK(std::string(without_stamp("[12:34] host: x")) == "host: x");
    CHECK(std::string(without_stamp("host: x")) == "host: x");

    return test_result();
}
