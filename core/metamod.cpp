/**
 * vim: set ts=4 sw=4 tw=99 noet :
 * ======================================================
 * Metamod:Source
 * Copyright (C) 2004-2010 AlliedModders LLC and authors.
 * All rights reserved.
 * ======================================================
 *
 * This software is provided 'as-is', without any express or implied warranty.
 * In no event will the authors be held liable for any damages arising from 
 * the use of this software.
 * 
 * Permission is granted to anyone to use this software for any purpose, 
 * including commercial applications, and to alter it and redistribute it 
 * freely, subject to the following restrictions:
 *
 * 1. The origin of this software must not be misrepresented; you must not 
 * claim that you wrote the original software. If you use this software in a 
 * product, an acknowledgment in the product documentation would be 
 * appreciated but is not required.
 * 2. Altered source versions must be plainly marked as such, and must not be
 * misrepresented as being the original software.
 * 3. This notice may not be removed or altered from any source distribution.
 */

#include <algorithm>
#include <cstdio>
#include <sys/stat.h>

#include "metamod_oslink.h"
#include "metamod.h"
#include "interface.h"
#include "eiface.h"
#include "metamod_version.h"
#include "metamod_provider.h"
#include "metamod_plugins.h"
#include "metamod_util.h"
#include "metamod_console.h"
#include "provider/provider_base.h"

#define X64_SUFFIX ".x64"

using namespace SourceMM;
using namespace SourceHook;
using namespace SourceHook::Impl;

/**
 * @brief Implementation of main SourceMM GameDLL functionality
 * @file sourcemm.cpp
 */

static void
InitializeVSP();

static int
LoadPluginsFromFile(const char *root, const char *filepath, int &skipped);

static int
LoadVDFPluginsFromDir(const char *root, const char *dir, int &skipped, VdfLoadMode mode);

struct game_dll_t
{
	CreateInterfaceFn factory;
};

static String mod_path;
static String runtime_path;
static String metamod_path;
static String full_bin_path;
static int vsp_version = 0;
static int gamedll_version = 0;
static const char *gamedll_interface_name = nullptr;
static int engine_build = SOURCE_ENGINE_UNKNOWN;
static List<game_dll_t *> gamedll_list;
static bool is_gamedll_loaded = false;
static bool in_first_level = true;
static bool is_game_init = false;
static bool vsp_load_requested = false;
static bool vsp_loaded = false;
static game_dll_t gamedll_info;
static MetamodSourceConVar *metamod_version = NULL;
static MetamodSourceConVar *mm_pluginsfile = NULL;
static MetamodSourceConVar *mm_basedir = NULL;
static CreateInterfaceFn engine_factory = NULL;
static CreateInterfaceFn physics_factory = NULL;
static CreateInterfaceFn filesystem_factory = NULL;
#if !defined( __amd64__ )
static CHookManagerAutoGen g_SH_HookManagerAutoGen(&g_SourceHook);
#endif
static META_RES last_meta_res;
static IServerPluginCallbacks *vsp_callbacks = NULL;
static bool were_plugins_loaded = false;
static bool g_bIsVspBridged = false;

MetamodSource g_Metamod;
PluginId g_PLID = Pl_Console;
CSourceHookImpl g_SourceHook(mm_LogMessage);
ISourceHook *g_SHPtr = &g_SourceHook;
SourceMM::ISmmAPI *g_pMetamod = &g_Metamod;

/* Helper Macro */
#define	IFACE_MACRO(orig,nam) \
	CPluginManager::CPlugin *pl; \
	SourceHook::List<IMetamodListener *>::iterator event; \
	IMetamodListener *api; \
	int mret = 0; \
	void *val = NULL; \
	for (PluginIter iter = g_PluginMngr._begin(); iter != g_PluginMngr._end(); iter++) { \
		pl = (*iter); \
		for (event=pl->m_Events.begin(); event!=pl->m_Events.end(); event++) { \
			api = (*event); \
			mret = META_IFACE_FAILED; \
			if ( (val=api->On##nam##Query(iface, &mret)) != NULL ) { \
				if (ret) *ret = mret; \
				return val; \
			} \
		} \
	} \
	return (orig)(iface, ret);

#define ITER_EVENT(evn, args) \
	CPluginManager::CPlugin *pl; \
	SourceHook::List<IMetamodListener *>::iterator event; \
	IMetamodListener *api; \
	for (PluginIter iter = g_PluginMngr._begin(); iter != g_PluginMngr._end(); iter++) { \
		pl = (*iter); \
		for (event=pl->m_Events.begin(); event!=pl->m_Events.end(); event++) { \
			api = (*event); \
			api->evn args; \
		} \
	}

static class ProviderCallbacks : public IMetamodSourceProviderCallbacks
{
	virtual void OnGameInit() override
	{
		if (is_game_init)
			return;

		provider->DisplayDevMsg("MMS: OnGameInit\n");

		if (vsp_load_requested)
			InitializeVSP();

		if (g_bIsVspBridged && !were_plugins_loaded)
		{
			mm_LoadPlugins(VdfLoadMode::DeferredOnly, true);
			g_PluginMngr.SetAllLoaded();
			were_plugins_loaded = true;
		}

		is_game_init = true;
	}

	virtual void OnLevelInit(char const* pMapName, char const* pMapEntities, char const* pOldLevel,
		char const* pLandmarkName, bool loadGame, bool background) override
	{
		provider->DisplayDevMsg("MMS: LevelInit\n");

		ITER_EVENT(OnLevelInit, (pMapName, pMapEntities, pOldLevel, pLandmarkName, loadGame, background));
	}

	virtual void OnLevelShutdown() override
	{
		provider->DisplayDevMsg("MMS: LevelShutdown\n");

		if (g_bIsVspBridged && !were_plugins_loaded)
		{
			mm_LoadPlugins(VdfLoadMode::DeferredOnly, true);
			g_PluginMngr.SetAllLoaded();
			were_plugins_loaded = true;
			in_first_level = true;
		}

		if (!in_first_level)
		{
			mm_LoadPlugins(VdfLoadMode::All);
		}
		else
		{
			in_first_level = false;
		}

		ITER_EVENT(OnLevelShutdown, ());
	}

	virtual bool OnCommand_Meta(IMetamodSourceCommandInfo* info) override
	{
		return Command_Meta(info);
	}

	virtual bool OnCommand_ClientMeta(MMSPlayer_t client, IMetamodSourceCommandInfo* info) override
	{
		return Command_ClientMeta(client, info);
	}
} s_ProviderCallbacks;

/* Initialize everything here */
void
mm_InitializeForLoad()
{
	char full_path[PATH_SIZE] = {0};
	GetFileOfAddress((void *)gamedll_info.factory, full_path, sizeof(full_path));
	full_bin_path.assign(full_path);

	/* Like Metamod, reload plugins at the end of the map.
	 * This is so plugins can hook everything on load, BUT, new plugins will be reloaded
	 * if the server is shut down (silly, but rare case).
	 */
	in_first_level = true;

	provider->SetCallbacks(&s_ProviderCallbacks);
}

bool
mm_DetectGameInformation()
{
	char game_path[PATH_SIZE];

	provider->GetGamePath(game_path, sizeof(game_path));

	mod_path.assign(game_path);
	runtime_path.assign(game_path);

	engine_build = provider->DetermineSourceEngine();

	// Xenbase: the BMS backend lives under the package, while GetBaseDir()
	// and the GameDLL factory must still describe the running mod.
	if (engine_build != SOURCE_ENGINE_BMS)
		return true;

	char module[PATH_SIZE];
	if (!GetFileOfAddress(&g_Metamod, module, sizeof(module)))
		return false;

	// Preserve mod-relative configuration for non-standard installations.
	static const char suffix[] = PATH_SEP_STR "addons" PATH_SEP_STR "metamod" PATH_SEP_STR "bin";
	char *filename = strrchr(module, PATH_SEP_CHAR);
	if (!filename || size_t(filename - module) < sizeof(suffix))
		return true;

	*filename = '\0';
	char *tail = filename - (sizeof(suffix) - 1);
	if (UTIL_PathCmp(tail, suffix))
	{
		*tail = '\0';
		if (!UTIL_PathCmp(module, game_path))
			runtime_path.assign(module);
	}
	return true;
}

void *
ServerFactory(const char *iface, int *ret)
{
	IFACE_MACRO(gamedll_info.factory, GameDLL);
}

// INI and VDF entries bind to the package that supplied the descriptor.
// In a split installation aliases retain that binding across console commands.
static bool
LoadConfiguredPlugin(const char *root, const char *file, const char *alias, bool &skipped)
{
	char full_path[PATH_SIZE], error[255];
	skipped = false;
	if (!g_Metamod.GetFullPluginPath(file, full_path, sizeof(full_path), root))
		return false;

	bool split = !UTIL_PathCmp(runtime_path.c_str(), mod_path.c_str());
	if (split && UTIL_PathCmp(root, mod_path.c_str()))
	{
		// A left-over local sourcemod.vdf must not start a second core.
		// Apply the same precedence to any duplicate path or alias.
		char shared[PATH_SIZE];
		const char *binding = alias && alias[0] ? g_PluginMngr.LookupAlias(alias) : nullptr;
		bool resolved = g_Metamod.GetFullPluginPath(file, shared, sizeof(shared), runtime_path.c_str());
		for (PluginIter iter = g_PluginMngr._begin(); iter != g_PluginMngr._end(); ++iter)
		{
			const char *loaded = (*iter)->m_File.c_str();
			if ((*iter)->m_Status < Pl_Paused || UTIL_PathCmp(loaded, full_path))
				continue;

			if ((resolved && UTIL_PathCmp(loaded, shared)) || (binding && UTIL_PathCmp(loaded, binding)))
			{
				// A second descriptor adds no plugin to the refresh statistics.
				if (alias && alias[0] && !binding)
					g_PluginMngr.SetAlias(alias, loaded);
				mm_LogMessage("[META] Skipping %s (already provided by %s)", full_path, loaded);
				return false;
			}
		}
	}

	if (alias && alias[0])
		g_PluginMngr.SetAlias(alias, split ? full_path : file);

	PluginId id = g_PluginMngr.Load(full_path, Pl_File, skipped, error, sizeof(error));
	CPluginManager::CPlugin *plugin = g_PluginMngr.FindById(id);
	if (id < Pl_MinId || !plugin || plugin->m_Status < Pl_Paused)
	{
		mm_LogMessage("[META] Failed to load plugin %s: %s", full_path, error);
		return false;
	}

	return true;
}

static int
LoadPluginsFromFile(const char *root, const char *filepath, int &skipped)
{
	FILE *fp;
	int total = 0;
	bool already;

	skipped = 0;

	fp = fopen(filepath, "rt");
	if (!fp)
	{
		return 0;
	}

	char buffer[PATH_SIZE + 64];
	const char *file;
	size_t length;
	while (!feof(fp) && fgets(buffer, sizeof(buffer), fp) != NULL)
	{
		if (!strchr(buffer, '\n') && !feof(fp))
		{
			// Never interpret the continuation of a truncated path as another DLL.
			int ch;
			do
			{
				ch = fgetc(fp);
			} while (ch != '\n' && ch != EOF);
			mm_LogMessage("[META] Ignoring oversized entry in %s", filepath);
			continue;
		}

		const char *alias = nullptr;
		UTIL_TrimLeft(buffer);
		UTIL_TrimRight(buffer);

		length = strlen(buffer);
		if (!length)
		{
			continue;
		}

		if (buffer[0] == '\0' || buffer[0] == ';' || strncmp(buffer, "//", 2) == 0)
		{
			continue;
		}

		file = buffer;
		if (buffer[0] == '"')
		{
			char *cptr = buffer;
			file = ++cptr;

			while (*cptr)
			{
				if (*cptr == '"')
				{
					*cptr = '\0';
					break;
				}
				cptr++;
			}
		}
		else
		{
			char *cptr = buffer;
			while (*cptr)
			{
				if (isspace(*cptr))
				{
					char *optr = cptr;
					while (*cptr && isspace(*cptr))
					{
						cptr++;
					}
					*optr = '\0';
					UTIL_TrimRight(cptr);
					if (*cptr && isalpha(*cptr))
					{
						alias = buffer;
						file = cptr;
					}
					break;
				}
				cptr++;
			}
		}
		if (!file[0])
		{
			continue;
		}

		if (LoadConfiguredPlugin(root, file, alias, already))
		{
			if (already)
				skipped++;
			else
				total++;
		}
	}
	fclose(fp);
	
	return total;
}

void InitializeVSP()
{
	if (g_bIsVspBridged)
		return;

	size_t len;
	char engine_file[PATH_SIZE];
	char engine_path[PATH_SIZE];
	char rel_path[PATH_SIZE * 2];

	GetFileOfAddress((void *)engine_factory, engine_file, sizeof(engine_file));

	/* Chop off the "engine" file part */
	len = strlen(engine_file);
	for (size_t i = len - 1; i < len; i--)
	{
		if (engine_file[i] == '/' || engine_file[i] == '\\')
		{
			engine_file[i] = '\0';
			break;
		}
	}

	/* If this fails the file either does not exist or
	 * on Windows the buffer may be too small. */
	if (abspath(engine_path, engine_file) == NULL)
	{
		engine_path[0] = '\0';
	}

	const char *usepath = metamod_path.c_str();
	if (UTIL_Relatize(rel_path, sizeof(rel_path), engine_path, metamod_path.c_str()))
	{
		usepath = rel_path;
	}

	char command[PATH_SIZE * 2];
	UTIL_Format(command, sizeof(command), "plugin_load \"%s\"\n", usepath);
	provider->ServerCommand(command);
}

/* Wrapper function.  This is called when the GameDLL thinks it's using
 * the engine's real engineFactory.
 */
static void *
EngineFactory(const char *iface, int *ret)
{
	IFACE_MACRO(engine_factory, Engine);
}

/* Wrapper function.  This is called when the GameDLL thinks it's using
 * the engine's real physicsFactory.
 */
static void *
PhysicsFactory(const char *iface, int *ret)
{
	IFACE_MACRO(physics_factory, Physics);
}

/* Wrapper function.  This is called when the GameDLL thinks it's using
 * the engine's real fileSystemFactory.
 */
static void *
FileSystemFactory(const char *iface, int *ret)
{
	IFACE_MACRO(filesystem_factory, FileSystem);
}

template<typename T>
class SaveAndSet {
public:
    SaveAndSet(T* location, const T& value)
     : location_(location),
       old_(*location)
    {
        *location_ = value;
    }
    ~SaveAndSet() {
        *location_ = old_;
    }

private:
    T* location_;
    T old_;
};

int
mm_LogMessage(const char *msg, ...)
{
	int ret = 0;
	static bool g_logging = false;
	if (g_logging) {
		return ret;
	}
	SaveAndSet<bool>(&g_logging, true);

	va_list ap;
	static char buffer[2048];

	va_start(ap, msg);
	size_t len = vsnprintf(buffer, sizeof(buffer) - 2, msg, ap);
	len = std::min<size_t>(len, sizeof(buffer) - 2);
	if (len < 0) {
		return ret;
	}

	va_end(ap);

	buffer[len++] = '\n';
	buffer[len] = '\0';

	
	if (!provider->LogMessage(buffer))
	{
		ret = fprintf(stdout, "%s", buffer);
	}
	provider->ConsolePrint(buffer);

	return ret;
}

void
mm_LoadPlugins(VdfLoadMode mode, bool initial)
{
	const char *pluginFile = initial ? provider->GetCommandLineValue("mm_pluginsfile", NULL) : nullptr;
	const char *mmBaseDir = initial ? provider->GetCommandLineValue("mm_basedir", NULL) : nullptr;
	if (!pluginFile) 
	{
		pluginFile = provider->GetConVarString(mm_pluginsfile);
		if (pluginFile == NULL)
		{
			pluginFile = "addons/metamod/metaplugins.ini";
		}
	}
	if (!mmBaseDir)
	{
		mmBaseDir = provider->GetConVarString(mm_basedir);
		if (mmBaseDir == NULL)
		{
			mmBaseDir = "addons/metamod";
		}
	}

	const char *roots[] = { runtime_path.c_str(), mod_path.c_str() };
	int count = UTIL_PathCmp(roots[0], roots[1]) ? 1 : 2;
	int total = 0, skipped = 0;
	for (int i = 0; i < count; i++)
	{
		char path[PATH_SIZE];
		int already = 0;
		if (mode != VdfLoadMode::EarlyOnly)
		{
			if (strlen(roots[i]) + 1 + strlen(pluginFile) < sizeof(path))
			{
				g_Metamod.PathFormat(path, sizeof(path), "%s/%s", roots[i], pluginFile);
				total += LoadPluginsFromFile(roots[i], path, already);
				skipped += already;
			}
			else
				mm_LogMessage("[META] Plugin list path too long: %s/%s", roots[i], pluginFile);
		}

		if (strlen(roots[i]) + 1 + strlen(mmBaseDir) >= sizeof(path))
		{
			mm_LogMessage("[META] Plugin directory path too long: %s/%s", roots[i], mmBaseDir);
			continue;
		}
		g_Metamod.PathFormat(path, sizeof(path), "%s/%s", roots[i], mmBaseDir);
		total += LoadVDFPluginsFromDir(roots[i], path, already, mode);
		skipped += already;
	}

	const char *suffix = total == 1 ? "" : "s";
	if (skipped)
		mm_LogMessage("[META] Loaded %d plugin%s (%d already loaded)", total, suffix, skipped);
	else
		mm_LogMessage("[META] Loaded %d plugin%s.", total, suffix);
}

void
mm_StartupMetamod(bool is_vsp_load)
{
	char buffer[255];

	UTIL_Format(buffer,
		sizeof(buffer),
		"%s%s",
		METAMOD_VERSION,
		is_vsp_load ? "V" : "");

	metamod_version = provider->CreateConVar("metamod_version", 
		METAMOD_VERSION, 
		"Metamod:Source Version",
		ConVarFlag_Notify|ConVarFlag_SpOnly);

	provider->SetConVarString(metamod_version, buffer);

	mm_pluginsfile = provider->CreateConVar("mm_pluginsfile", 
#if defined WIN32 || defined _WIN32
		"addons\\metamod\\metaplugins.ini", 
#else
		"addons/metamod/metaplugins.ini",
#endif
		"Metamod:Source Plugins File",
		ConVarFlag_SpOnly);

	mm_basedir = provider->CreateConVar("mm_basedir",
#if defined __linux__ || defined __APPLE__
		"addons/metamod",
#else
		"addons\\metamod",
#endif
		"Metamod:Source Base Folder",
		ConVarFlag_SpOnly);
	
	g_bIsVspBridged = is_vsp_load;

	if (!is_vsp_load)
	{
		mm_LoadPlugins(VdfLoadMode::All, true);
		in_first_level = true;
	}
	else
	{
		/*
		 * VSP normally defers all MetaMod plugins until GameInit. Allow
		 * individual VDFs to opt into the earlier engine startup phase,
		 * while deliberately leaving the initial load incomplete.
		 */
		mm_LoadPlugins(VdfLoadMode::EarlyOnly, true);
	}
}

void
mm_InitializeGlobals(CreateInterfaceFn engineFactory, 
					 CreateInterfaceFn physicsFactory,
					 CreateInterfaceFn filesystemFactory,
					 CGlobalVars *pGlobals)
{
	engine_factory = engineFactory;
	physics_factory = physicsFactory;
	filesystem_factory = filesystemFactory;
	gpGlobals = pGlobals;
	provider->Notify_DLLInit_Pre(engineFactory, gamedll_info.factory);
}

void
mm_UnloadMetamod()
{
	/* Unload plugins */
	g_PluginMngr.UnloadAll();

	provider->Notify_DLLShutdown_Pre();

	g_SourceHook.CompleteShutdown();
}

void MetamodSource::LogMsg(ISmmPlugin *pl, const char *msg, ...)
{
	va_list ap;
	char buffer[2048];
	
	va_start(ap, msg);
	UTIL_FormatArgs(buffer, sizeof(buffer), msg, ap);
	va_end(ap);

	mm_LogMessage("[%s] %s", pl->GetLogTag(), buffer);
}

CreateInterfaceFn MetamodSource::GetEngineFactory(bool syn/* =true */)
{
	if (syn)
		return EngineFactory;
	return engine_factory;
}

CreateInterfaceFn MetamodSource::GetPhysicsFactory(bool syn/* =true */)
{
	if (syn)
		return PhysicsFactory;
	return physics_factory;
}

CreateInterfaceFn MetamodSource::GetFileSystemFactory(bool syn/* =true */)
{
	if (syn)
		return FileSystemFactory;
	return filesystem_factory;
}

CreateInterfaceFn MetamodSource::GetServerFactory(bool syn/* =true */)
{
	if (syn)
		return ServerFactory;
	return gamedll_info.factory;
}

CGlobalVars *MetamodSource::GetCGlobals()
{
	return gpGlobals;
}

void MetamodSource::SetLastMetaReturn(META_RES res)
{
	last_meta_res = res;
}

META_RES MetamodSource::GetLastMetaReturn()
{
	return last_meta_res;
}

void MetamodSource::ConPrint(const char *str)
{
	provider->ConsolePrint(str);
}

void MetamodSource::ConPrintf(const char *fmt, ...)
{
	va_list ap;
	char buffer[2048];

	va_start(ap, fmt);
	UTIL_FormatArgs(buffer, sizeof(buffer), fmt, ap);
	va_end(ap);

	provider->ConsolePrint(buffer);
}

void MetamodSource::GetApiVersions(int &major, int &minor, int &plvers, int &plmin)
{
	major = METAMOD_API_MAJOR;
	minor = METAMOD_API_MINOR;
	plvers = METAMOD_PLAPI_VERSION;
	plmin = PLAPI_MIN_VERSION;
}

void MetamodSource::GetShVersions(int &shvers, int &shimpl)
{
	shvers = SH_IFACE_VERSION;
	shimpl = SH_IMPL_VERSION;
}

int MetamodSource::FormatIface(char iface[], size_t maxlength)
{
	size_t length = strlen(iface);
	size_t i;
	int num = 0;

	for (i = length - 1; i + 1 > 0; i--)
	{
		if (!isdigit(iface[i]))
		{
			if (i != length - 1)
			{
				num = 1;
			}
			break;
		}
	}

	if ( (num && (maxlength <= length)) || (!num && (maxlength <= length + 3)) )
	{
		return -1;
	}

	if (i != length - 1)
	{
		num = atoi(&(iface[++i]));
	}

	num++;

	snprintf(&(iface[i]), 4, "%03d", num);

	return num;
}

void *MetamodSource::InterfaceSearch(CreateInterfaceFn fn, const char *iface, int max, int *ret)
{
	char _if[256];	/* assume no interface goes beyond this */
	size_t len = strlen(iface);
	int num = 0;
	void *pf = NULL;

	if (max > 999)
	{
		max = 999;
	}

	if (len + 4 > sizeof(_if))
	{
		if (ret)
		{
			*ret = META_IFACE_FAILED;
		}
		return NULL;
	}

	strcpy(_if, iface);

	do
	{
		if ((pf = (fn)(_if, ret)) != NULL)
		{
			break;
		}
		if (num > max)
		{
			break;
		}
	} while ((num = FormatIface(_if, len+1)));

	return pf;
}

void *MetamodSource::VInterfaceMatch(CreateInterfaceFn fn, const char *iface, int min)
{
	char buffer[256];	/* assume no interface will go beyond this */
	size_t len = strlen(iface);
	int ret;			/* just in case something doesn't handle NULL properly */

	if (len > sizeof(buffer) - 4)
	{
		return NULL;
	}

	strcpy(buffer, iface);

	if (min != -1)
	{
		char *ptr = &buffer[len - 1];
		int digits = 0;
		while (isdigit(*ptr) && digits <=3)
		{
			*ptr = '\0';
			digits++;
			ptr--;
		}
		if (digits != 3)
		{
			/* for now, assume this is an error */
			strcpy(buffer, iface);
		}
		else
		{
			char num[4];
			min = (min == 0) ? 1 : min;
			snprintf(num, sizeof(num), "%03d", min);
			strcat(buffer, num);
		}
	}

	return InterfaceSearch(fn, buffer, IFACE_MAXNUM, &ret);
}

const char *MetamodSource::GetBaseDir()
{
	return mod_path.c_str();
}

size_t MetamodSource::PathFormat(char *buffer, size_t len, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	size_t mylen = UTIL_FormatArgs(buffer, len, fmt, ap);
	va_end(ap);

	for (size_t i = 0; i < mylen; i++)
	{
		if (buffer[i] == ALT_SEP_CHAR)
		{
			buffer[i] = PATH_SEP_CHAR;
		}
	}

	return mylen;
}

void MetamodSource::ClientConPrintf(MMSPlayer_t client, const char *fmt, ...)
{
	va_list ap;
	char buffer[2048];

	va_start(ap, fmt);
	UTIL_FormatArgs(buffer, sizeof(buffer), fmt, ap);
	va_end(ap);

	provider->ClientConsolePrint(client, buffer);
}

void MetamodSource::EnableVSPListener()
{
	if (is_game_init && !vsp_load_requested && !vsp_loaded)
	{
		InitializeVSP();
	}

	vsp_load_requested = true;
}

int MetamodSource::GetVSPVersion()
{
	return vsp_version;
}

int MetamodSource::GetGameDLLVersion()
{
	return gamedll_version;
}

void *MetamodSource::MetaFactory(const char *iface, int *ret, PluginId *id)
{
	if (id)
	{
		*id = 0;
	}

	if (!iface)
	{
		return NULL;
	}

	/* First check ours... we get first chance! */
	if (strcmp(iface, MMIFACE_SOURCEHOOK) == 0)
	{
		if (ret)
		{
			*ret = META_IFACE_OK;
		}
		return static_cast<void *>(static_cast<SourceHook::ISourceHook *>(&g_SourceHook));
	}
	else if (strcmp(iface, MMIFACE_PLMANAGER) == 0)
	{
		if (ret)
		{
			*ret = META_IFACE_OK;
		}
		return static_cast<void *>(static_cast<ISmmPluginManager *>(&g_PluginMngr));
	}
#if !defined( __amd64__ )
	else if (strcmp(iface, MMIFACE_SH_HOOKMANAUTOGEN) == 0)
	{
		if (ret)
		{
			*ret = META_IFACE_OK;
		}
		return static_cast<void *>(static_cast<SourceHook::IHookManagerAutoGen *>(&g_SH_HookManagerAutoGen));
	}
#endif
	CPluginManager::CPlugin *pl;
	List<IMetamodListener *>::iterator event;
	IMetamodListener *api;
	void *value;
	
	int subret = 0;
	for (PluginIter iter = g_PluginMngr._begin();
		 iter != g_PluginMngr._end();
		 iter++)
	{
		pl = (*iter);
		for (event = pl->m_Events.begin(); event != pl->m_Events.end(); event++)
		{
			api = (*event);
			subret = META_IFACE_FAILED;
			if ((value = api->OnMetamodQuery(iface, &subret)) != NULL)
			{
				if (ret)
				{
					*ret = subret;
				}
				if (id)
				{
					*id = pl->m_Id;
				}
				return value;
			}
		}
	}

	if (ret)
	{
		*ret = META_IFACE_FAILED;
	}

	return NULL;
}

void MetamodSource::AddListener(ISmmPlugin *plugin, IMetamodListener *pListener)
{
	CPluginManager::CPlugin *pl = g_PluginMngr.FindByAPI(plugin);

	pl->m_Events.push_back(pListener);
}

const char *MetamodSource::GetGameBinaryPath()
{
	return full_bin_path.c_str();
}

const char *MetamodSource::GetRuntimeDir() const
{
	return runtime_path.c_str();
}

bool MetamodSource::RegisterConCommandBase(ISmmPlugin *plugin, ConCommandBase *pCommand)
{
	if (provider->IsConCommandBaseACommand(pCommand))
		return RegisterConCommand(plugin, (ProviderConCommand *)pCommand);
	else
		return RegisterConVar(plugin, (ProviderConVar *)pCommand);
}

void MetamodSource::UnregisterConCommandBase(ISmmPlugin *plugin, ConCommandBase *pCommand)
{
	if (provider->IsConCommandBaseACommand(pCommand))
		UnregisterConCommand(plugin, (ProviderConCommand *)pCommand);
	else
		UnregisterConVar(plugin, (ProviderConVar *)pCommand);
}

bool MetamodSource::RegisterConCommand(ISmmPlugin *plugin, ProviderConCommand *pCommand)
{
	g_PluginMngr.AddPluginCmd(plugin, pCommand);
	return provider->RegisterConCommand(pCommand);
}

bool MetamodSource::RegisterConVar(ISmmPlugin *plugin, ProviderConVar *pVar)
{
	g_PluginMngr.AddPluginCvar(plugin, pVar);
	return provider->RegisterConVar(pVar);
}

void MetamodSource::UnregisterConCommand(ISmmPlugin *plugin, ProviderConCommand *pCommand)
{
	CPluginManager::CPlugin *pOrig = g_PluginMngr.FindByAPI(plugin);

	g_PluginMngr.RemovePluginCmd(plugin, pCommand);
	UnregisterConCommand(pOrig ? pOrig->m_Id : 0, pCommand);
}

void MetamodSource::UnregisterConVar(ISmmPlugin *plugin, ProviderConVar *pVar)
{
	CPluginManager::CPlugin *pOrig = g_PluginMngr.FindByAPI(plugin);

	g_PluginMngr.RemovePluginCvar(plugin, pVar);
	UnregisterConVar(pOrig ? pOrig->m_Id : 0, pVar);
}

void MetamodSource::UnregisterConCommand(PluginId id, ProviderConCommand *pCommand)
{
	PluginIter iter;
	CPluginManager::CPlugin *pPlugin;
	List<IMetamodListener *>::iterator event;
	IMetamodListener *pML;
	for (iter=g_PluginMngr._begin(); iter!=g_PluginMngr._end(); iter++)
	{
		pPlugin = (*iter);
		if (pPlugin->m_Status < Pl_Paused)
		{
			continue;
		}
		/* Only valid for plugins >= 12 (v1:6, SourceMM 1.5) */
		if (pPlugin->m_API->GetApiVersion() < 12)
		{
			continue;
		}

		if(pPlugin->m_API->GetApiVersion() < 17)
		{
			for(event=pPlugin->m_Events.begin();
				 event != pPlugin->m_Events.end();
				 event++)
			{
				pML = (*event);
				pML->OnUnlinkConCommandBase(id, (ConCommandBase *)pCommand);
			}
		}
		else
		{
			for(event=pPlugin->m_Events.begin();
				 event != pPlugin->m_Events.end();
				 event++)
			{
				pML = (*event);
				pML->OnUnlinkConCommand(id, pCommand);
			}
		}
	}

	return provider->UnregisterConCommand(pCommand);
}

void MetamodSource::UnregisterConVar(PluginId id, ProviderConVar *pVar)
{
	PluginIter iter;
	CPluginManager::CPlugin *pPlugin;
	List<IMetamodListener *>::iterator event;
	IMetamodListener *pML;
	for(iter=g_PluginMngr._begin(); iter != g_PluginMngr._end(); iter++)
	{
		pPlugin = (*iter);
		if(pPlugin->m_Status < Pl_Paused)
		{
			continue;
		}
		/* Only valid for plugins >= 12 (v1:6, SourceMM 1.5) */
		if(pPlugin->m_API->GetApiVersion() < 12)
		{
			continue;
		}

		if(pPlugin->m_API->GetApiVersion() < 17)
		{
			for(event=pPlugin->m_Events.begin();
				 event != pPlugin->m_Events.end();
				 event++)
			{
				pML = (*event);
				pML->OnUnlinkConCommandBase(id, (ConCommandBase *)pVar);
			}
		}
		else
		{
			for(event=pPlugin->m_Events.begin();
				 event != pPlugin->m_Events.end();
				 event++)
			{
				pML = (*event);
				pML->OnUnlinkConVar(id, pVar);
			}
		}
	}

	return provider->UnregisterConVar(pVar);
}

int MetamodSource::GetUserMessageCount()
{
	return provider->GetUserMessageCount();
}

int MetamodSource::FindUserMessage(const char *name, int *size/* =NULL */)
{
	return provider->FindUserMessage(name, size);
}

const char *MetamodSource::GetUserMessage(int index, int *size/* =NULL */)
{
	return provider->GetUserMessage(index, size);
}

int MetamodSource::GetSourceEngineBuild()
{
	return engine_build;
}

void MetamodSource::NotifyVSPListening(IServerPluginCallbacks *callbacks, int version)
{
	if (version != -1)
		vsp_version = version;
	
	vsp_callbacks = callbacks;
	ITER_EVENT(OnVSPListening, (callbacks));

	if (is_gamedll_loaded)
	{
		/*
		 * MM:S is loaded as a game DLL so we need to set these for mm_IsVspBridged() and
		 * mm_IsVspLoadComplete()
		 */
		g_bIsVspBridged = true;
		were_plugins_loaded = true;
	}
}

IServerPluginCallbacks *MetamodSource::GetVSPInfo(int *pVersion)
{
	if (pVersion)
	{
		*pVersion = vsp_version;
	}

	return vsp_callbacks;
}

size_t MetamodSource::Format(char *buffer, size_t maxlength, const char *format, ...)
{
	va_list ap;
	size_t result;

	va_start(ap, format);
	result = FormatArgs(buffer, maxlength, format, ap);
	va_end(ap);

	return result;
}

size_t MetamodSource::FormatArgs(char *buffer, size_t maxlength, const char *format, va_list ap)
{
	return UTIL_FormatArgs(buffer, maxlength, format, ap);
}

bool MetamodSource::IsLoadedAsGameDLL()
{
	return is_gamedll_loaded;
}

void MetamodSource::SetGameDLLInfo(CreateInterfaceFn serverFactory, const char *pGameDllIfaceName, int version, bool loaded)
{
	gamedll_info.factory = serverFactory;
	gamedll_interface_name = pGameDllIfaceName;
	gamedll_version = version;
	is_gamedll_loaded = loaded;
}

void MetamodSource::SetVSPListener(const char *path)
{
	metamod_path.assign(path);
}

bool MetamodSource::GetFullPluginPath(const char *plugin, char *buffer, size_t len, const char *root)
{
	const char *pext, *ext;

	if (!plugin || !*plugin)
		return false;

	if (_IsPathSepChar(plugin[0]) || (plugin[1] == ':' && _IsPathSepChar(plugin[2])))
	{
		if (strlen(plugin) >= len)
		{
			mm_LogMessage("[META] Plugin path too long: %s", plugin);
			return false;
		}
		PathFormat(buffer, len, "%s", plugin);
		return true;
	}

	// Console paths have no descriptor. Try the shared installation first.
	if (!root)
	{
		struct stat info;
		if (!UTIL_PathCmp(runtime_path.c_str(), mod_path.c_str())
			&& GetFullPluginPath(plugin, buffer, len, runtime_path.c_str())
			&& stat(buffer, &info) == 0)
			return true;
		root = mod_path.c_str();
	}

	/* Attempt to find a file extension */
	pext = UTIL_GetExtension(plugin);
	/* Add an extension if there's none there */
	if (!pext)
	{
#if defined(WIN32) || defined(_WIN32)
#if defined(WIN64) || defined(_WIN64)
		ext = X64_SUFFIX BINARY_EXT;
#else
		ext = BINARY_EXT;
#endif
#elif defined __APPLE__
#if defined (__x86_64__)
		ext = X64_SUFFIX BINARY_EXT;
#else
		ext = BINARY_EXT;
#endif
#else
#if defined(__x86_64__)
		ext = X64_SUFFIX BINARY_EXT;
#else
		ext = "_i486" BINARY_EXT;
#endif
#endif
	}
	else
	{
		ext = "";
	}

	/* Format the new path */
	if (strlen(root) + 1 + strlen(plugin) + strlen(ext) >= len)
	{
		mm_LogMessage("[META] Plugin path too long: %s/%s%s", root, plugin, ext);
		return false;
	}
	PathFormat(buffer, len, "%s/%s%s", root, plugin, ext);

	/* If path was passed without extension and it doesn't exist with "<suffix>.<ext>" try ".<ext>" */
#if defined(WIN64) || defined (_WIN64) || defined(__linux__) || defined(__x86_64__)
	struct stat s;
	if (!pext && stat(buffer, &s) != 0)
	{
		PathFormat(buffer, len, "%s/%s" BINARY_EXT, root, plugin);
	}
#endif

	return true;
}

const char *MetamodSource::GetGameDLLInterfaceName() const
{
	return gamedll_interface_name;
}

static bool
ProcessVDF(const char *root, const char *path, bool &skipped, VdfLoadMode mode)
{
	bool before_game_init;
	char alias[32], file[PATH_SIZE];

	if (!provider->ProcessVDF(path,
	                          file,
	                          sizeof(file),
	                          alias,
	                          sizeof(alias),
	                          before_game_init))
	{
		skipped = false;
		return false;
	}

	if ((mode == VdfLoadMode::EarlyOnly && !before_game_init)
		|| (mode == VdfLoadMode::DeferredOnly && before_game_init))
	{
		skipped = false;
		return false;
	}

	return LoadConfiguredPlugin(root, file, alias, skipped);
}

static int
LoadVDFPluginsFromDir(const char *root, const char *dir, int &skipped, VdfLoadMode mode)
{
	bool success, skip;
	int total = 0;
	char path[PATH_SIZE];

	skipped = 0;

#if defined _MSC_VER
	HANDLE hFind;
	WIN32_FIND_DATA fd;
	char error[255];

	if (strlen(dir) + sizeof("\\*.vdf") > sizeof(path))
	{
		mm_LogMessage("[META] VDF search path too long: %s", dir);
		return 0;
	}
	g_Metamod.PathFormat(path, sizeof(path), "%s\\*.vdf", dir);
	if ((hFind = FindFirstFile(path, &fd)) == INVALID_HANDLE_VALUE)
	{
		DWORD dw = GetLastError();
		if (dw == ERROR_FILE_NOT_FOUND || dw == ERROR_PATH_NOT_FOUND)
			return 0;

		FormatMessage(FORMAT_MESSAGE_FROM_SYSTEM|FORMAT_MESSAGE_IGNORE_INSERTS,
			NULL,
			dw,
			MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
			error,
			sizeof(error),
			NULL);
		mm_LogMessage("[META] Could not open folder \"%s\" (%s)", dir, error);
		return 0;
	}

	do
	{
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			continue;
		if (strlen(dir) + 1 + strlen(fd.cFileName) >= sizeof(path))
		{
			mm_LogMessage("[META] VDF path too long: %s/%s", dir, fd.cFileName);
			continue;
		}
		g_Metamod.PathFormat(path, sizeof(path), "%s\\%s", dir, fd.cFileName);
		/* Read the descriptor we found, without searching other game paths. */
		success = ProcessVDF(root, path, skip, mode);
		if (skip)
			skipped++;
		else if (success)
			total++;
	} while (FindNextFile(hFind, &fd));

	FindClose(hFind);
#else
	DIR *pDir;
	struct dirent *pEnt;
	int extidx;

	if ((pDir = opendir(dir)) == NULL)
	{
		if (errno == ENOENT)
			return 0;
		mm_LogMessage("[META] Could not open folder \"%s\" (%s)", dir, strerror(errno));
		return 0;
	}

	while ((pEnt = readdir(pDir)) != NULL)
	{
		if (strcmp(pEnt->d_name, ".") == 0
			|| strcmp(pEnt->d_name, "..") == 0)
		{
			continue;
		}
		extidx = strlen(pEnt->d_name) - 4;
		if (extidx < 0 || stricmp(&pEnt->d_name[extidx], ".vdf"))
		{
			continue;
		}
		if (strlen(dir) + 1 + strlen(pEnt->d_name) >= sizeof(path))
		{
			mm_LogMessage("[META] VDF path too long: %s/%s", dir, pEnt->d_name);
			continue;
		}
		g_Metamod.PathFormat(path, sizeof(path), "%s/%s", dir, pEnt->d_name);
		/* Read the descriptor we found, without searching other game paths. */
		success = ProcessVDF(root, path, skip, mode);
		if (skip)
			skipped++;
		else if (success)
			total++;
	}

	closedir(pDir);
#endif

	return total;
}

bool
mm_IsVspBridged()
{
	return g_bIsVspBridged;
}

bool
mm_IsVspLoadComplete()
{
	return were_plugins_loaded;
}

