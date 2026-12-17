#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

std::wstring toWide(const std::string& utf8);
std::string toUtf8(const std::wstring& w);
std::string lower(std::string s);
// Case-insensitive substring test (ASCII letters; the rest compared as is).
bool containsNoCase(const std::string& haystack, const std::string& needle);

std::filesystem::path u8(const std::string& utf8Path);
std::string pathU8(const std::filesystem::path& p);

// "1.91 MB", "48 712", "Oct 20, 2026  19:01".
std::string formatBytes(int64_t bytes);
std::string formatCount(int64_t n);
std::string formatDate(int64_t unixSeconds);
std::string formatLength(float meters, bool metric);

int64_t nowSeconds();
// A file's modification time as Unix seconds (0 when it can't be read).
int64_t fileTimeSeconds(const std::filesystem::path& p);

// Where the app keeps its library and caches: %LOCALAPPDATA%\CreativeCell
// unless set (command line --data <dir>).
void setDataDir(const std::filesystem::path& dir);
const std::filesystem::path& dataDir();
std::filesystem::path exeDir();

// A file's quick identity, the same from its path (the app) and from its
// bytes as a stream (Explorer's thumbnail handler, which gets no path): its
// size and a hash of its first and last kFingerprintSpan bytes.
constexpr size_t kFingerprintSpan = 64 * 1024;
uint64_t contentFingerprint(uint64_t size, const void* head, size_t headLen, const void* tail, size_t tailLen);
uint64_t fileFingerprint(const std::filesystem::path& p);  // 0: can't be read
// Where the app's thumbnails are found by fingerprint: thumbs/byfile/<16 hex>,
// a text file holding the asset's id (its picture: thumbs/<id>.png). `data`:
// the data folder (Explorer's handler: the default one, not --data's).
std::filesystem::path thumbRefFile(const std::filesystem::path& data, uint64_t fingerprint);
std::filesystem::path defaultDataDir();  // %LOCALAPPDATA%\CreativeCell (not made)

// Timings of the thumbnail work, for finding what's slow: with the
// environment variable CC_PROFILE=1, one line per step appended to
// <data>/thumb_profile.csv (t_ms since start, step, asset id, ms, bytes).
// Any thread. Off: nothing is done.
bool profiling();
double profileNowMs();
void profileRecord(const char* step, int64_t id, double ms, int64_t bytes = 0);

// Windows shell.
void revealInExplorer(const std::string& utf8Path);
bool openWithDefaultApp(const std::string& utf8Path);
// To the Recycle Bin (can be restored from there).
bool moveToRecycleBin(const std::vector<std::string>& utf8Paths);
