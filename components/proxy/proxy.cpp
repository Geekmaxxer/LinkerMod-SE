#include "stdafx.h"

#include <cctype>
#include <fstream>
#include <string>

static std::vector<HMODULE> g_modules;

struct ProxyMapEntry
{
	const char* process;
	std::vector<const char*> libraries;
};

static const ProxyMapEntry g_proxyMap[] =
{
	{"BlackOps.exe",		{"game_mod.dll"}},
	{"CoDBORadiant.exe",	{"radiant_mod.dll"}},
	{"AssetViewer.exe",		{"asset_viewer.dll"}},
	{"cod2map.exe",			{"cod2map.dll"}},
	{"cod2rad.exe",			{"cod2rad.dll"}},
	{"linker_pc.exe",		{"linker_pc.dll"}}
};

static bool IsEnvTruthy(const char* name)
{
	char val[32]{};
	const DWORD len = GetEnvironmentVariableA(name, val, static_cast<DWORD>(sizeof(val)));
	if (len == 0 || len >= sizeof(val))
		return false;
	return val[0] == '1' || val[0] == 'y' || val[0] == 'Y' || val[0] == 't' || val[0] == 'T';
}

static bool ParseIniBoolVal(const std::string& lowerVal, bool& outVal)
{
	if (lowerVal == "1" || lowerVal == "true" || lowerVal == "yes" || lowerVal == "on")
	{
		outVal = true;
		return true;
	}
	if (lowerVal == "0" || lowerVal == "false" || lowerVal == "no" || lowerVal == "off")
	{
		outVal = false;
		return true;
	}
	return false;
}

static bool IsDisabledByIni(const char* exeDir)
{
	if (!exeDir || !exeDir[0])
		return false;

	// Prefer documented primary config path <exeDir>\linkermod-se\linkermod-se.ini,
	// falling back to legacy root <exeDir>\linkermod-se.ini if not found.
	std::ifstream file(std::string(exeDir) + "\\linkermod-se\\linkermod-se.ini");
	if (!file.is_open())
	{
		file.open(std::string(exeDir) + "\\linkermod-se.ini");
		if (!file.is_open())
			return false;
	}

	auto trim = [](std::string& s) {
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
	};
	auto toLower = [](std::string& s) {
		for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	};

	bool hasProxyEnabled = false;
	bool proxyEnabled = true;
	bool hasGeneralEnabled = false;
	bool generalEnabled = true;
	bool dllExplicitlyDisabled = false;

	std::string line;
	std::string section;
	bool firstLine = true;
	while (std::getline(file, line))
	{
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (firstLine)
		{
			firstLine = false;
			if (line.size() >= 3 &&
				static_cast<unsigned char>(line[0]) == 0xEF &&
				static_cast<unsigned char>(line[1]) == 0xBB &&
				static_cast<unsigned char>(line[2]) == 0xBF)
			{
				line.erase(0, 3);
			}
		}
		const auto comment = line.find_first_of("#;");
		if (comment != std::string::npos)
			line.erase(comment);
		trim(line);
		if (line.empty()) continue;
		if (line.front() == '[' && line.back() == ']' && line.size() >= 2)
		{
			section = line.substr(1, line.size() - 2);
			trim(section);
			toLower(section);
			continue;
		}
		if (section != "proxy" && section != "general") continue;
		const auto eq = line.find('=');
		if (eq == std::string::npos) continue;
		std::string key = line.substr(0, eq);
		std::string val = line.substr(eq + 1);
		trim(key);
		trim(val);
		toLower(key);
		toLower(val);

		if (section == "proxy")
		{
			bool b = true;
			if ((key == "enabled" || key == "enable") && ParseIniBoolVal(val, b))
			{
				hasProxyEnabled = true;
				proxyEnabled = b;
			}
			else if (key == "dll" && (val.empty() || val == "0" || val == "false" || val == "no" || val == "off" || val == "none" || val == "disabled"))
			{
				dllExplicitlyDisabled = true;
			}
		}
		else if (section == "general")
		{
			bool b = true;
			if ((key == "enabled" || key == "enable") && ParseIniBoolVal(val, b))
			{
				hasGeneralEnabled = true;
				generalEnabled = b;
			}
			else if (key == "dll" && (val.empty() || val == "0" || val == "false" || val == "no" || val == "off" || val == "none" || val == "disabled"))
			{
				dllExplicitlyDisabled = true;
			}
		}
	}

	if (dllExplicitlyDisabled)
		return true;
	if (hasProxyEnabled && !proxyEnabled)
		return true;
	if (hasGeneralEnabled && !generalEnabled)
		return true;
	return false;
}

static HMODULE LoadModLibrary(const char* exeDir, const char* library)
{
	char candidate[MAX_PATH * 2]{};
	if (exeDir && exeDir[0])
	{
		// Prefer <exeDir>\bin\<library>, then <exeDir>\<library>
		sprintf_s(candidate, "%s\\bin\\%s", exeDir, library);
		if (GetFileAttributesA(candidate) != INVALID_FILE_ATTRIBUTES)
		{
			return LoadLibraryA(candidate);
		}
		sprintf_s(candidate, "%s\\%s", exeDir, library);
		if (GetFileAttributesA(candidate) != INVALID_FILE_ATTRIBUTES)
		{
			return LoadLibraryA(candidate);
		}
	}
	return LoadLibraryA(library);
}

BOOL WINAPI Proxy_Init(HINSTANCE /*hInst*/, DWORD reason)
{
	if (reason != DLL_PROCESS_ATTACH)
		return FALSE;

	char fullPath[MAX_PATH * 2]{};
	const DWORD len = GetModuleFileNameA(nullptr, fullPath, static_cast<DWORD>(_countof(fullPath)));
	if (len == 0 || len >= _countof(fullPath))
		return FALSE;

	char* slash = strrchr(fullPath, '\\');
	if (!slash)
		return FALSE;

	// Safe non-overlapping extraction (fixes upstream stack-overread bug)
	const char* exeName = slash + 1;
	std::string exeDir(fullPath, static_cast<std::size_t>(slash - fullPath));

	if (IsEnvTruthy("LINKERMOD_SE_DISABLE") || IsDisabledByIni(exeDir.c_str()))
	{
		OutputDebugStringA("[LMSE/proxy] Disabled by environment or linkermod-se.ini; running pure winmm passthrough.\n");
		return TRUE;
	}

	const bool headless = IsEnvTruthy("LINKERMOD_SE_HEADLESS");

	for (const auto& entry : g_proxyMap)
	{
		if (_stricmp(exeName, entry.process) != 0)
			continue;

		for (const auto& library : entry.libraries)
		{
			HMODULE h = LoadModLibrary(exeDir.c_str(), library);
			if (!h)
			{
				char msg[1024]{};
				const DWORD err = GetLastError();
				const int offset = sprintf_s(msg, "LinkerMod-SE proxy failed to load '%s' (Win32 %lu):\n", library, err);
				if (offset > 0 && static_cast<std::size_t>(offset) < sizeof(msg))
				{
					FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
						nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
						msg + offset, static_cast<DWORD>(sizeof(msg) - offset), nullptr);
				}
				OutputDebugStringA(msg);
				if (!headless)
					MessageBoxA(nullptr, msg, "LinkerMod-SE", MB_ICONERROR);

				TerminateProcess(GetCurrentProcess(), err ? err : 1);
				return FALSE;
			}

			g_modules.push_back(h);
		}

		break;
	}

	return TRUE;
}

BOOL WINAPI Proxy_Free(HINSTANCE /*hInst*/, DWORD reason, LPVOID lpReserved)
{
	if (reason != DLL_PROCESS_DETACH)
		return FALSE;

	// Only FreeLibrary during explicit unload; during process exit (lpReserved != nullptr)
	// calling FreeLibrary inside DllMain violates loader-lock rules.
	if (lpReserved == nullptr)
	{
		while (!g_modules.empty())
		{
			HMODULE h = g_modules.back();
			g_modules.pop_back();
			if (h)
				FreeLibrary(h);
		}
	}
	else
	{
		g_modules.clear();
	}

	return TRUE;
}
