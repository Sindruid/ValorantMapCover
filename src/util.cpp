#include "util.hpp"

#include <util/platform.h>

#include <chrono>
#include <cstdio>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
#include <dpapi.h>
#include <shellapi.h>

namespace mapcover {

double now_s()
{
	using namespace std::chrono;
	return duration<double>(steady_clock::now().time_since_epoch()).count();
}

std::string str(obs_data_t *d, const char *key)
{
	const char *s = d ? obs_data_get_string(d, key) : nullptr;
	return s ? s : "";
}

std::string jstr(const std::string &s)
{
	std::string o = "\"";
	for (unsigned char c : s) {
		switch (c) {
		case '"':
			o += "\\\"";
			break;
		case '\\':
			o += "\\\\";
			break;
		case '\n':
			o += "\\n";
			break;
		case '\r':
			o += "\\r";
			break;
		case '\t':
			o += "\\t";
			break;
		default:
			if (c < 0x20) {
				char b[8];
				snprintf(b, sizeof b, "\\u%04x", c);
				o += b;
			} else {
				o += (char)c;
			}
		}
	}
	return o + "\"";
}

std::string trim(const std::string &s)
{
	size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
	return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::vector<std::string> split(const std::string &s, char sep)
{
	std::vector<std::string> out;
	size_t i = 0;
	while (i <= s.size()) {
		size_t j = s.find(sep, i);
		if (j == std::string::npos)
			j = s.size();
		std::string t = trim(s.substr(i, j - i));
		if (!t.empty())
			out.push_back(t);
		i = j + 1;
	}
	return out;
}

std::string lower(std::string s)
{
	for (auto &c : s)
		c = (char)tolower((unsigned char)c);
	return s;
}

std::string config_path(const char *name)
{
	char *p = obs_module_config_path(name);
	std::string s = p ? p : "";
	bfree(p);
	return s;
}

std::string module_data_path(const char *name)
{
	char *p = obs_module_file(name);
	std::string s = p ? p : "";
	bfree(p);
	return s;
}

bool file_exists(const std::string &path)
{
	return !path.empty() && os_file_exists(path.c_str());
}

std::wstring widen(const std::string &s)
{
	int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
	std::wstring w(n > 0 ? n - 1 : 0, L'\0');
	if (n > 1)
		MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
	return w;
}

std::string narrow(const std::wstring &w)
{
	int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
	std::string s(n > 0 ? n - 1 : 0, '\0');
	if (n > 1)
		WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
	return s;
}

void open_url(const std::string &url)
{
	if (url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0)
		return;
	for (unsigned char c : url)
		if (c < 0x20 || c == 0x7f)
			return; // (no address has these)
	ShellExecuteW(nullptr, L"open", widen(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// ------------------------------------------------------------------ DPAPI

static const char ENTROPY[] = "Valorant Map Cover";

std::string protect(const std::string &plain)
{
	DATA_BLOB in{(DWORD)plain.size(), (BYTE *)plain.data()}, ent{sizeof(ENTROPY) - 1, (BYTE *)ENTROPY}, out{};
	if (!CryptProtectData(&in, L"Valorant Map Cover", &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
		return "";
	std::string b64;
	DWORD n = 0;
	const DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
	if (CryptBinaryToStringA(out.pbData, out.cbData, flags, nullptr, &n) && n) {
		b64.resize(n);
		if (CryptBinaryToStringA(out.pbData, out.cbData, flags, b64.data(), &n))
			b64.resize(n);
		else
			b64.clear();
	}
	SecureZeroMemory(out.pbData, out.cbData);
	LocalFree(out.pbData);
	return b64;
}

bool unprotect(const std::string &b64, std::string &plain)
{
	DWORD n = 0;
	if (b64.empty() ||
	    !CryptStringToBinaryA(b64.c_str(), (DWORD)b64.size(), CRYPT_STRING_BASE64, nullptr, &n, nullptr, nullptr))
		return false;
	std::string raw(n, '\0');
	if (!CryptStringToBinaryA(b64.c_str(), (DWORD)b64.size(), CRYPT_STRING_BASE64, (BYTE *)raw.data(), &n, nullptr,
				  nullptr))
		return false;
	DATA_BLOB in{n, (BYTE *)raw.data()}, ent{sizeof(ENTROPY) - 1, (BYTE *)ENTROPY}, out{};
	if (!CryptUnprotectData(&in, nullptr, &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
		return false;
	plain.assign((const char *)out.pbData, out.cbData);
	SecureZeroMemory(out.pbData, out.cbData);
	LocalFree(out.pbData);
	return true;
}

} // namespace mapcover
