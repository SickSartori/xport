#pragma once

// Recomp Achievements (third_party/rl_achievements): RecompLauncher's achievements, checked by its rules on the game's
// memory. Started outside RecompLauncher (no RL_SESSION), every call does nothing.
//
// The rules' addresses are the game's own, as in its XBE and as a debugger on the Xbox shows them: the game runs at
// them here. Its heap has no fixed physical address in a port, so the rules reach it through pointers, as the game
// does.

#include <string>

namespace xport::pc {

// Once the game's XBE is in place, before its first frame. version: the port's, for the lists' "versions".
void achievements_start(const char* version);
// Each game frame shown (the GPU thread): checks the rules.
void achievements_frame();
// Every file the game reads from its hard disk: a read of its saves (UDATA) tells the launcher a save was loaded.
void achievements_file_read(const std::string& xbox_path);
// Unlocks from now on count as Casual (a cheat, a scripted input). reason: a short word.
void achievements_casual(const char* reason);

}  // namespace xport::pc
