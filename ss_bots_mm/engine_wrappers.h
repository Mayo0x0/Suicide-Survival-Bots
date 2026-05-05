/**
 * engine_wrappers.h  -  copied from Metamod:Source sample plugin.
 * Provides portable edict/globals access across Source engine versions.
 */

#ifndef _INCLUDE_SOURCE_ENGINE_WRAPPERS_
#define _INCLUDE_SOURCE_ENGINE_WRAPPERS_

#include <eiface.h>

extern IVEngineServer *engine;
extern CGlobalVars *gpGlobals;

#define ENGINE_CALL(func) SH_CALL(engine, &IVEngineServer::func)

#if !defined METAMOD_PLAPI_VERSION
#define GetEngineFactory engineFactory
#define GetServerFactory serverFactory
#define MM_Format snprintf
#define GetCGlobals pGlobals
#else
#define MM_Format g_SMAPI->Format
#endif

#if SOURCE_ENGINE <= SE_DARKMESSIAH
class CCommand
{
public:
	const char *ArgS()           { return engine->Cmd_Args(); }
	int         ArgC()           { return engine->Cmd_Argc(); }
	const char *Arg(int index)   { return engine->Cmd_Argv(index); }
};
#define CVAR_INTERFACE_VERSION VENGINE_CVAR_INTERFACE_VERSION
#endif

#if SOURCE_ENGINE >= SE_LEFT4DEAD
inline int IndexOfEdict(const edict_t *pEdict)
{
	return (int)(pEdict - gpGlobals->pEdicts);
}
inline edict_t *PEntityOfEntIndex(int iEntIndex)
{
	if (iEntIndex >= 0 && iEntIndex < gpGlobals->maxEntities)
		return (edict_t *)(gpGlobals->pEdicts + iEntIndex);
	return NULL;
}
#else
inline int IndexOfEdict(const edict_t *pEdict)
{
	return engine->IndexOfEdict(pEdict);
}
inline edict_t *PEntityOfEntIndex(int iEntIndex)
{
	return engine->PEntityOfEntIndex(iEntIndex);
}
#endif

#endif // _INCLUDE_SOURCE_ENGINE_WRAPPERS_
