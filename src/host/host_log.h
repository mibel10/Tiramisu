// tiramisu/src/host/host_log.h
// LocalState logger — on console there is no ETW and no stderr; a log file
// in LocalState (plus Device Portal file pull) is the ONLY diagnosis path.
#ifndef TIRAMISU_HOST_LOG_H
#define TIRAMISU_HOST_LOG_H

#include <cstddef>
#include <string>

namespace longan {

// resolve LocalState once and open the log file (append). Returns the
// LocalState directory (UTF-8) for later use (drive_c mount), empty on fail.
std::string log_open(const std::string& package_path);
// The LocalState directory log_open resolved (empty before log_open).
const std::string& log_local_state();
void log_line(const char* line);
// Per-game log tee: while a title runs, every line also lands in
// LocalState\logs\<title-slug>.log (launch_guard.h: 2 MB rotation, newest
// 20 titles kept), so a crash bundle references a file with only that
// title's lines. log_set_game("") / log_clear_game() ends the tee.
void log_set_game(const std::string& game);
void log_clear_game();
// LocalState-relative per-game log of the running title ("" when idle),
// e.g. "logs/celeste-1a2b3c.log" — what crash reports quote.
std::string log_game_log_rel();
// Tail of the running title's per-game log (0 = none/idle).
size_t log_read_game_disk_tail(char* out, size_t cap);
// Read the last bytes of the on-disk log (tiramisu.log) — evidence that
// survives a crash. Returns the byte count written to out (0 = no file).
size_t log_read_disk_tail(char* out, size_t cap);
void log_close();

// In-memory ring of recent log lines (the UI dashboard uses it; web
// /api/logs reads the on-disk file, not the ring).
// Lines longer than 220 chars are truncated; oldest fall off at the cap.
void log_get_recent(char* out, size_t cap, size_t max_lines = static_cast<size_t>(-1));
unsigned log_recent_count();

} // namespace longan

#endif
