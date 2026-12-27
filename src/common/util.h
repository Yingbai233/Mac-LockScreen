#pragma once
#include <windows.h>
#include <string>
#include <vector>

// ---- string / path helpers ------------------------------------------------
std::wstring Utf8ToWide(const std::string& s);
std::string  WideToUtf8(const std::wstring& s);
std::wstring Trim(const std::wstring& s);
std::wstring ToLower(const std::wstring& s);
bool FileExists(const std::wstring& path);
bool DirExists(const std::wstring& path);
bool CreateDirRecursive(const std::wstring& path);
std::wstring GetExeDirOf(HMODULE mod = nullptr);
std::wstring PathJoin(const std::wstring& a, const std::wstring& b);
std::wstring FileNameOf(const std::wstring& path);
std::wstring ExpandEnv(const std::wstring& s);
bool ReadFileBytes(const std::wstring& path, std::vector<BYTE>& out);
bool TextFileReadW(const std::wstring& path, std::wstring& out);
bool TextFileWriteUtf8(const std::wstring& path, const std::wstring& text);

// ---- base64 -----------------------------------------------------------------
std::string Base64Encode(const BYTE* data, size_t len);
std::vector<BYTE> Base64Decode(const std::string& s);

// ---- misc -------------------------------------------------------------------
std::wstring GetLocalUserName();
std::wstring GetComputerNameStr();
bool IsUserAdmin();
// Work-area-independent bounds of the primary display in virtual-screen coordinates.
bool GetPrimaryMonitorRect(RECT* out);
std::wstring FormatWinError(DWORD err);
bool ParseHexColor(const std::wstring& s, float& r, float& g, float& b);
std::wstring FormatTimePattern(int hour, int minute, int second, bool h24);
std::wstring FormatTimePattern(int hour, int minute, int second, bool h24, int lang);
std::wstring FormatDateAuto(const std::wstring& customFormat, const SYSTEMTIME& st, bool zh);
std::wstring FormatDateAuto(const std::wstring& customFormat, const SYSTEMTIME& st, int lang);

// ---- logging ----------------------------------------------------------------
void LogInit(const std::wstring& fileName, bool enabled);
void LogEnable(bool enabled);
bool LogIsEnabled();
void LogLine(const wchar_t* fmt, ...);
