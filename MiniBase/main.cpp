#include "main.h"
#include <thread>
#include <string>
#include <cstdio>
#include <cstdarg>
#include <cstring>

extern HINSTANCE hDLL;

// ---------------------------------------------------------------------------
// qtr3_patch.log: written next to the DLL, flushed on every line.  It tells
// us exactly how far the patch got when the game crashes.
// ---------------------------------------------------------------------------

static FILE *g_patchLog = nullptr;
static LPTOP_LEVEL_EXCEPTION_FILTER g_prevFilter = nullptr;

// Feature switches, read from qtr3_patch.cfg next to the DLL.  All are on by
// default; the file only exists to bisect a crash.
struct PatchCfg
{
	bool hex;      // DllMain client.dll/hw.dll byte patches
	bool bounds;   // player hull fix
	bool color;    // colored console chat
	bool symbols;  // GetCharABCWidthsW hook
	bool wide;     // widescreen/FOV fix
	bool voice;    // stereo boombox voice
};

static PatchCfg g_cfg = { true, true, true, true, true, true };

void PatchLog(const char *fmt, ...)
{
	if (!g_patchLog)
		return;
	va_list ap;
	va_start(ap, fmt);
	vfprintf(g_patchLog, fmt, ap);
	va_end(ap);
	fputc('\n', g_patchLog);
	fflush(g_patchLog);
}

static LONG WINAPI PatchExcFilter(EXCEPTION_POINTERS *ep)
{
	if (ep && ep->ExceptionRecord)
	{
		PatchLog("EXCEPTION code=0x%08lx addr=%p",
			(unsigned long)ep->ExceptionRecord->ExceptionCode,
			ep->ExceptionRecord->ExceptionAddress);

		HMODULE mod = nullptr;
		if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
			GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			(LPCSTR)ep->ExceptionRecord->ExceptionAddress, &mod) && mod)
		{
			char path[MAX_PATH] = { 0 };
			GetModuleFileNameA(mod, path, MAX_PATH);
			PatchLog("EXCEPTION module=%s base=%p",
				path, (void *)mod);
		}
	}
	if (g_prevFilter)
		return g_prevFilter(ep);
	return EXCEPTION_CONTINUE_SEARCH;
}

static void ConfigLoad(const char *dir)
{
	char path[MAX_PATH] = { 0 };
	strcpy(path, dir);
	strcat(path, "qtr3_patch.cfg");

	FILE *f = fopen(path, "r");
	if (!f)
	{
		PatchLog("config: no qtr3_patch.cfg, all features on");
		return;
	}

	char line[256];
	while (fgets(line, sizeof(line), f))
	{
		char *eq = strchr(line, '=');
		if (!eq)
			continue;
		*eq = 0;
		int v = atoi(eq + 1);

		char *k = line;
		while (*k == ' ' || *k == '\t')
			k++;
		char *end = k + strlen(k);
		while (end > k && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n'))
			*--end = 0;

		if (!stricmp(k, "hex")) g_cfg.hex = v != 0;
		else if (!stricmp(k, "bounds")) g_cfg.bounds = v != 0;
		else if (!stricmp(k, "color")) g_cfg.color = v != 0;
		else if (!stricmp(k, "symbols")) g_cfg.symbols = v != 0;
		else if (!stricmp(k, "wide")) g_cfg.wide = v != 0;
		else if (!stricmp(k, "voice")) g_cfg.voice = v != 0;
	}
	fclose(f);

	PatchLog("config: hex=%d bounds=%d color=%d symbols=%d wide=%d voice=%d",
		g_cfg.hex, g_cfg.bounds, g_cfg.color, g_cfg.symbols, g_cfg.wide, g_cfg.voice);
}

static void PatchLogInit()
{
	char path[MAX_PATH] = { 0 };
	GetModuleFileNameA(hDLL, path, MAX_PATH);
	char *slash = strrchr(path, '\\');
	if (slash)
		slash[1] = 0;
	else
		path[0] = 0;

	char dir[MAX_PATH] = { 0 };
	strcpy(dir, path);
	strcat(path, "qtr3_patch.log");

	g_patchLog = fopen(path, "a");
	if (!g_patchLog)
	{
		// game folder not writable (Program Files): fall back to %TEMP%
		char tmp[MAX_PATH] = { 0 };
		if (GetTempPathA(MAX_PATH, tmp))
		{
			strcat(tmp, "qtr3_patch.log");
			g_patchLog = fopen(tmp, "a");
		}
	}
	if (g_patchLog)
	{
		fprintf(g_patchLog, "\n=== qtr3 patch %s ===\n", __DATE__ " " __TIME__);
		fflush(g_patchLog);
	}

	ConfigLoad(dir);
}

extern void FixPlayerBounds();
extern void SearchPrintConsole();
extern void SymbolsViewFix();
extern void widescreen_patch();
extern void VoicePatch();

HINSTANCE hDLL;

cl_clientfunc_t *g_pClient = nullptr;
cl_enginefunc_t *g_pEngine = nullptr;
engine_studio_api_t *g_pStudio = nullptr;

cl_clientfunc_t g_Client;
cl_enginefunc_t g_Engine;
engine_studio_api_t g_Studio;
PColor24 Console_TextColor;

char* BaseDir;
bool FirstFrame = false;

std::vector<uint8_t> HexToBytes(const std::string& hex) {
	std::vector<uint8_t> bytes;

	for (unsigned int i = 0; i < hex.length(); i += 2) {
		std::string byteString = hex.substr(i, 2);
		uint8_t byte = (uint8_t)strtol(byteString.c_str(), NULL, 16);
		bytes.push_back(byte);
	}

	return bytes;
}

bool HexReplaceInLibrary(std::string libraryPath, std::string hexSearch, std::string hexReplace, uint8_t wcard, uint64_t offset) {
	const uint8_t wildcard = wcard;
	auto search_comparator = [&wildcard](uint8_t val1, uint8_t val2)
	{
		return (val1 == val2 || (wildcard && val2 == wildcard));
	};
	auto replace_comparator = [&wildcard](uint8_t val, uint8_t val2)
	{
		if (!wildcard)
			return val;
		else if (val == wildcard)
		{
			return val2;
		}

		return val;
	};

	auto libraryAddress = GetModuleHandleA(libraryPath.c_str());
	if (!libraryAddress)
	{
		PatchLog("hex: module '%s' not loaded yet", libraryPath.c_str());
		return false;
	}
	auto dosHeader = (IMAGE_DOS_HEADER *)libraryAddress;
	auto peHeader = (IMAGE_NT_HEADERS *)((uintptr_t)libraryAddress + (uintptr_t)dosHeader->e_lfanew);

	std::vector<uint8_t> searchbytes = HexToBytes(hexSearch);
	std::vector<uint8_t> replacebytes = HexToBytes(hexReplace);

	auto searchSize = hexSearch.length() / 2;
	auto codeBase = (uintptr_t)libraryAddress + peHeader->OptionalHeader.BaseOfCode;
	auto codeSize = peHeader->OptionalHeader.SizeOfCode;
	auto codeEnd = codeBase + codeSize;
	auto codeSearchEnd = codeEnd - searchSize + 1;
	auto cstart = (uint8_t*)codeBase;
	for (;;)
	{
		uint8_t* res = std::search(cstart, (uint8_t*)codeSearchEnd, searchbytes.begin(), searchbytes.end(), search_comparator);
		if (res >= (uint8_t*)codeSearchEnd)
		{
			break;
		}
		DWORD oldProt;
		VirtualProtect((LPVOID)res, searchbytes.size(), PAGE_EXECUTE_READWRITE, &oldProt);
		std::transform(replacebytes.begin(), replacebytes.end(), res + offset, res + offset, replace_comparator);
		VirtualProtect((LPVOID)res, searchbytes.size(), oldProt, &oldProt);
		cstart = res + searchbytes.size();
	}
	return true;
}

// The hex patches run in DllMain, but the module may not be loaded yet
// depending on the loader.  Retry once the client/engine tables are found.
static bool g_hexClientDone = false;
static bool g_hexHwDone = false;

static void ApplyStaticFixes()
{
	if (!g_hexClientDone)
	{
		bool ok = true;
		ok = HexReplaceInLibrary("cstrike/cl_dlls/client.dll", "7ECC880A", "76CC880A", 0xCC, 0) && ok;
		ok = HexReplaceInLibrary("cstrike/cl_dlls/client.dll", "817C24CC00030000", "817C24CC01000000", 0xCC, 0) && ok;
		ok = HexReplaceInLibrary("cstrike/cl_dlls/client.dll", "3D000300CC8B4424CC", "3D010000CC8B4424CC", 0xCC, 0) && ok;
		g_hexClientDone = ok;
		PatchLog("hex client.dll done=%d", ok);
	}

	if (!g_hexHwDone)
	{
		g_hexHwDone = HexReplaceInLibrary("hw.dll", "1885C07403C600008D85", "1885C07414C600008D85", 0, 0);
		PatchLog("hex hw.dll done=%d", g_hexHwDone);
	}
}

void ModuleLoaded()
{
	PatchLog("ModuleLoaded enter");
	ApplyStaticFixes();

	InitDetoursCompat();
	PatchLog("minhook initialized");

	if (g_cfg.bounds)
	{
		FixPlayerBounds();
		PatchLog("player bounds done");
	}
	else PatchLog("player bounds skipped");

	if (g_cfg.color)
	{
		offset.ConsoleColorInitalize();
		PatchLog("console color init done");

		SearchPrintConsole();
		PatchLog("console print hook done");
	}
	else PatchLog("console color skipped");

	if (g_cfg.symbols)
	{
		SymbolsViewFix();
		PatchLog("symbols view fix done");
	}
	else PatchLog("symbols view fix skipped");

	if (g_cfg.wide)
	{
		widescreen_patch();
		PatchLog("widescreen done");
	}
	else PatchLog("widescreen skipped");

	if (g_cfg.voice)
	{
		VoicePatch();
		PatchLog("voice patch done");
	}
	else PatchLog("voice patch skipped");

	FirstFrame = true;
}

void ModuleEntry()
{
	PatchLog("ModuleEntry: waiting for modules/tables");
	DWORD ClientTable = NULL, EngineTable = NULL, StudioTable = NULL;
	while (1)
	{
		if (offset.GetModuleInfo())
		{
			if (!ClientTable)
			{
				ClientTable = offset.FindClientTable();
				if (ClientTable)
				{
					g_pClient = (cl_clientfunc_t*)ClientTable;
					offset.CopyClient();
					PatchLog("client table %p", (void *)ClientTable);
				}
				else continue;
			}

			if (!EngineTable)
			{
				EngineTable = offset.FindEngineTable();
				if (EngineTable)
				{
					g_pEngine = (cl_enginefunc_t*)EngineTable;
					offset.CopyEngine();
					PatchLog("engine table %p", (void *)EngineTable);
				}
				else continue;
			}

			if (!StudioTable)
			{
				StudioTable = offset.FindStudioTable();
				if (StudioTable)
				{
					g_pStudio = (engine_studio_api_t*)StudioTable;
					offset.CopyStudio();
					PatchLog("studio table %p", (void *)StudioTable);
				}
				else continue;
			}

			if (ClientTable && EngineTable && StudioTable)
			{
				ModuleLoaded();
				return;
			}
		}
		std::this_thread::sleep_for(100ms);
	}
}

// Miles RIB provider entry (5 args, stdcall -> _RIB_Main@20 with MSVC).
extern "C" __declspec( dllexport ) BOOL WINAPI RIB_Main ( LPVOID lp, LPVOID lp2, LPVOID lp3, LPVOID lp4, LPVOID lp5 ) 
{
	PatchLog("RIB_Main called");
	return TRUE;
}

// Older Miles builds use the 2-argument entry.  DllMain/our worker does the
// real work, this only has to pop the right number of stack bytes.
extern "C" __declspec( dllexport ) int __stdcall RIB_Main2 ( unsigned int provider, unsigned int up_down )
{
	PatchLog("RIB_Main@8 called up=%u", up_down);
	return 1;
}

DWORD WINAPI ThreadEntry(LPVOID lpThreadParameter)
{
	PatchLog("ThreadEntry: starting ModuleEntry");
	std::thread(ModuleEntry).detach();
	return NULL;
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpReserved){
	switch (fdwReason)
	{
		case DLL_PROCESS_ATTACH:
			hDLL = hinstDLL;

			// ASI loaders (Miles/ExtraMirror) may FreeLibrary the plugin when
			// they do not recognise its entry point; pin the module so the
			// worker thread can never end up executing unmapped code.
			{
				HMODULE pinned = nullptr;
				BOOL ok = GetModuleHandleExA(
					GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
					(LPCSTR)&ModuleLoaded, &pinned);
				PatchLogInit();
				PatchLog("DllMain attach dll=%p pin=%d", (void *)hinstDLL, ok ? 1 : 0);
			}
			g_prevFilter = SetUnhandledExceptionFilter(PatchExcFilter);

			if (g_cfg.hex)
				ApplyStaticFixes();
			else
				PatchLog("hex patches skipped");

			CreateThread(0, 0, ThreadEntry, 0, 0, 0);
			PatchLog("worker thread created");

			return TRUE;
		}
	return FALSE;
}