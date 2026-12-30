/**
 * vim: set ts=4 :
 * =============================================================================
 * SourceMod Sample Extension
 * Copyright (C) 2004-2008 AlliedModders LLC.  All rights reserved.
 * =============================================================================
 *
 * This program is free software; you can redistribute it and/or modify it under
 * the terms of the GNU General Public License, version 3.0, as published by the
 * Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE.  See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 * As a special exception, AlliedModders LLC gives you permission to link the
 * code of this program (as well as its derivative works) to "Half-Life 2," the
 * "Source Engine," the "SourcePawn JIT," and any Game MODs that run on software
 * by the Valve Corporation.  You must obey the GNU General Public License in
 * all respects for all other code used.  Additionally, AlliedModders LLC grants
 * this exception to all derivative works.  AlliedModders LLC defines further
 * exceptions, found in LICENSE.txt (as of this writing, version JULY-31-2007),
 * or <http://www.sourcemod.net/license.php>.
 *
 * Version: $Id$
*/

#include "extension.h"
#include "convarhelper.h"
#include "CDetour/detours.h"
#include "iplayerinfo.h"
#include <sourcehook.h>
#include <sh_memory.h>
#include <IEngineTrace.h>
#include <server_class.h>
#include <ispatialpartition.h>
#include <utlvector.h>
#include <string_t.h>

#define VPROF_ENABLED
#include <tier0/vprof.h>

#define SetBit(A,I)		((A)[(I) >> 5] |= (1 << ((I) & 31)))
#define ClearBit(A,I)	((A)[(I) >> 5] &= ~(1 << ((I) & 31)))
#define CheckBit(A,I)	!!((A)[(I) >> 5] & (1 << ((I) & 31)))

#if defined PLATFORM_LINUX
	#if defined KE_ARCH_X86
		#define SERVER_BIN 		"cstrike/bin/server_srv.so"
		#define ENGINE_BIN 		"bin/engine_srv.so"
		#define LIBTIER0_BIN	"bin/libtier0_srv.so"
		#define DEDICATED_BIN	"bin/dedicated_srv.so"
		#define VSCRIPT_BIN		"bin/vscript_srv.so"
	#elif defined KE_ARCH_X64
		#define SERVER_BIN 		"cstrike/bin/linux64/server_srv.so"
		#define ENGINE_BIN 		"bin/linux64/engine_srv.so"
		#define LIBTIER0_BIN	"bin/linux64/libtier0_srv.so"
		#define DEDICATED_BIN	"bin/linux64/dedicated_srv.so"
		#define VSCRIPT_BIN		"bin/linux64/vscript_srv.so"
	#else
		#error "unsupported architecture"
	#endif
#else
	#error "This extension is only supported for linux x86/x86-64"
#endif

bool UTIL_ContainsDataTable(SendTable *pTable, const char *name)
{
	const char *pname = pTable->GetName();
	int props = pTable->GetNumProps();
	SendProp *prop;
	SendTable *table;

	if (pname && strcmp(name, pname) == 0)
		return true;

	for (int i=0; i<props; i++)
	{
		prop = pTable->GetProp(i);

		if ((table = prop->GetDataTable()) != NULL)
		{
			pname = table->GetName();
			if (pname && strcmp(name, pname) == 0)
				return true;

			if (UTIL_ContainsDataTable(table, name))
				return true;
		}
	}

	return false;
}

void UTIL_StringToVector( float *pVector, const char *pString )
{
	char *pstr, *pfront, tempString[128];
	int	j;

	Q_strncpy( tempString, pString, sizeof(tempString) );
	pstr = pfront = tempString;

	for ( j = 0; j < 3; j++ )			// lifted from pr_edict.c
	{
		pVector[j] = atof( pfront );

		// skip any leading whitespace
		while ( *pstr && *pstr <= ' ' )
			pstr++;

		// skip to next whitespace
		while ( *pstr && *pstr > ' ' )
			pstr++;

		if (!*pstr)
			break;

		pstr++;
		pfront = pstr;
	}

	for ( j++; j < 3; j++ )
	{
		pVector[j] = 0;
	}
}

class CTraceFilterSimple : public CTraceFilter
{
public:
	virtual bool ShouldHitEntity( IHandleEntity *pHandleEntity, int contentsMask ) = 0;
	virtual void SetPassEntity( const IHandleEntity *pPassEntity ) = 0;
	virtual void SetCollisionGroup( int iCollisionGroup ) = 0;
};

class CTraceFilterSkipTwoEntities : public CTraceFilterSimple
{
public:
	virtual bool ShouldHitEntity( IHandleEntity *pHandleEntity, int contentsMask ) = 0;
	virtual void SetPassEntity2( const IHandleEntity *pPassEntity2 ) = 0;
};

struct SrcdsPatch
{
	const char *pSignature; // function symbol
	const unsigned char *pPatchSignature; // original opcode signature | function symbol for functionCall = true
	const char *pPatchPattern; // pattern = x/?, ? = ignore signature
	const unsigned char *pPatch; // replace with bytes
	const char *pPatchApplyMask; // '+' = replace byte, '-' = keep original. Length must equal strlen(pPatchPattern), or strlen(pPatch) when functionCall = true
	const char *pLibrary; // library of function symbol pSignature

	int range = 0x400; // search range: scan up to this many bytes for the signature
	int occurrences = 1; // maximum(!) number of occurences to patch
	bool functionCall = false; // true = FindFunctionCall (pPatchSignature = function symbol) | false = FindPattern
	const char *pFunctionLibrary = ""; // library of function symbol pPatchSignature for functionCall = true

	struct Restore
	{
		unsigned char *pOriginal = NULL;
		uintptr_t pPatchAddress = 0;
		struct Restore *pNext = NULL;
	} *pRestore = NULL;

	uintptr_t pAddress = 0;
	uintptr_t pSignatureAddress = 0;
};

class CBaseEntity;
struct variant_hax
{
	const char *pszValue;
};

// Full layout of variant_t (game/server/variant_t.h)
struct variant_data_t
{
	union
	{
		bool bVal;
		const char *iszVal;
		int iVal;
		float flVal;
		float vecVal[3];
		unsigned int rgbaVal;
	};
	unsigned int eVal; // CHandle<CBaseEntity>
	int fieldType;
};

#if defined KE_ARCH_X64
static_assert(sizeof(variant_data_t) == 24 && offsetof(variant_data_t, fieldType) == 20, "variant_t layout mismatch");
#else
static_assert(sizeof(variant_data_t) == 20 && offsetof(variant_data_t, fieldType) == 16, "variant_t layout mismatch");
#endif

// Full layout of ScriptVariant_t (public/vscript/variant.h)
struct script_variant_t
{
	union
	{
		void *pData;
		unsigned char padding[8];
	};
	short type;
	unsigned short flags;
};

static_assert(offsetof(script_variant_t, type) == 8 && offsetof(script_variant_t, flags) == 10, "ScriptVariant_t layout mismatch");

// tagSQObject (squirrel.h)
struct script_object_t
{
	int type;
	void *pValue;
};

struct ResponseContext_t
{
	string_t m_iszName;
	string_t m_iszValue;
	float m_fExpirationTime;
};

struct inputdata_t
{
	// The entity that initially caused this chain of output events.
	CBaseEntity *pActivator;
	// The entity that fired this particular output.
	CBaseEntity *pCaller;
	// The data parameter for this output.
	variant_hax value;
	// The unique ID of the output that was fired.
	int nOutputID;
};

typedef bool (*ShouldHitFunc_t)( IHandleEntity *pHandleEntity, int contentsMask );

uintptr_t FindPattern(uintptr_t BaseAddr, const unsigned char *pData, const char *pPattern, size_t MaxSize);
uintptr_t FindFunctionCall(uintptr_t BaseAddr, uintptr_t Function, size_t MaxSize);
uintptr_t FindFunctionAddressByPattern(uintptr_t StartAddr, size_t MaxSize);

/**
 * @file extension.cpp
 * @brief Implement extension code here.
*/

CSSFixes g_Interface;
SMEXT_LINK(&g_Interface);

ConVar *g_SvForceCTSpawn = CreateConVar("sv_cssfixes_force_ct_spawnpoints", "1", FCVAR_NOTIFY, "Forces all spawnpoints to be on CT side");
ConVar *g_SvSkipCashReset = CreateConVar("sv_cssfixes_skip_cash_reset", "1", FCVAR_NOTIFY, "Skip reset cash to 16000 when buying an item");
ConVar *g_SvAlwaysTransmitPointViewControl = CreateConVar("sv_cssfixes_always_transmit_point_viewcontrol", "0", FCVAR_NOTIFY, "Always transmit point_viewcontrol for debugging purposes");
ConVar *g_SvLogs = CreateConVar("sv_cssfixes_logs", "0", FCVAR_NOTIFY, "Add extra logs of action performed");

std::vector<SrcdsPatch> gs_Patches = {};

IGameConfig *g_pGameConf = NULL;

CDetour *g_pDetour_InputTestActivator = NULL;
CDetour *g_pDetour_PostConstructor = NULL;
CDetour *g_pDetour_CreateEntityByName = NULL;
CDetour *g_pDetour_PassesFilterImpl = NULL;
CDetour *g_pDetour_FindUseEntity = NULL;
CDetour *g_pDetour_CTraceFilterSimple = NULL;
CDetour *g_pDetour_KeyValue = NULL;
CDetour *g_pDetour_FireBullets = NULL;
CDetour *g_pDetour_SwingOrStab = NULL;
CDetour *g_pDetour_VariantSet = NULL;
CDetour *g_pDetour_AnalyzeCameras = NULL;
CDetour *g_pDetour_StartFixedCameraShot = NULL;
CDetour *g_pDetour_ScriptTraceLineEx = NULL;
CDetour *g_pDetour_ScriptTraceHull = NULL;
CDetour *g_pDetour_ScriptGetValue = NULL;
int g_SH_SkipTwoEntitiesShouldHitEntity = 0;
int g_SH_SimpleShouldHitEntity = 0;

int g_iMaxPlayers = 0;

uintptr_t g_CTraceFilterNoNPCsOrPlayer = 0;
CTraceFilterSkipTwoEntities *g_CTraceFilterSkipTwoEntities = NULL;
CTraceFilterSimple *g_CTraceFilterSimple = NULL;

/* Fix crash in CBaseFilter::InputTestActivator */
DETOUR_DECL_MEMBER1(DETOUR_InputTestActivator, void, inputdata_t *, inputdata)
{
	if (!inputdata || !inputdata->pActivator || !inputdata->pCaller)
		return;

	DETOUR_MEMBER_CALL(DETOUR_InputTestActivator)(inputdata);
}

/* Fix logic_case OnDefault firing without its value: variant_t::Set has no FIELD_INPUT case and voids the variant.
 * COutputVariant::Set (only used by m_OnDefault) is the only caller passing FIELD_INPUT, with a variant_t as data. */
DETOUR_DECL_MEMBER2(DETOUR_VariantSet, void, int, fieldType, void *, pData)
{
	if (fieldType == FIELD_INPUT && pData)
	{
		*(variant_data_t *)this = *(const variant_data_t *)pData;
		return;
	}

	DETOUR_MEMBER_CALL(DETOUR_VariantSet)(fieldType, pData);
}

/* Fix SourceTV using freed cameras: CHLTVDirector::m_pFixedCameras holds raw pointers and is only filled on level init,
 * so a point_viewcontrol removed during play stays in it until the next map. */
#define MAX_NUM_CAMERAS 64 // game/server/hltvdirector.h

typedef CBaseEntity *(*FindEntityByClassname_t)(void *pEntityList, CBaseEntity *pStartEntity, const char *szName, void *pFilter);

FindEntityByClassname_t g_pFindEntityByClassname = NULL;
void *g_pEntityList = NULL;
int g_iNumFixedCamerasOffset = 0;
int g_iFixedCamerasOffset = 0;

// Drops the removed cameras from the director's list and returns how many are left.
// The stored pointers are only compared with the live entities, never dereferenced.
// BuildCameraList isn't used for this because it also turns every camera back towards its target.
int RemoveDeadFixedCameras(void *pDirector)
{
	int &iNumCameras = *(int *)((uint8_t *)pDirector + g_iNumFixedCamerasOffset);
	CBaseEntity **ppCameras = (CBaseEntity **)((uint8_t *)pDirector + g_iFixedCamerasOffset);

	// More than the array can hold means the offsets are outdated: leave the memory alone
	if (iNumCameras <= 0 || iNumCameras > MAX_NUM_CAMERAS)
		return iNumCameras;

	bool bAlive[MAX_NUM_CAMERAS] = {};
	CBaseEntity *pCamera = NULL;

	while ((pCamera = g_pFindEntityByClassname(g_pEntityList, pCamera, "point_viewcontrol", NULL)) != NULL)
	{
		for (int i = 0; i < iNumCameras; i++)
		{
			if (ppCameras[i] == pCamera)
				bAlive[i] = true;
		}
	}

	int iAlive = 0;
	for (int i = 0; i < iNumCameras; i++)
	{
		if (bAlive[i])
			ppCameras[iAlive++] = ppCameras[i];
	}

	if (iAlive != iNumCameras)
	{
		if (g_SvLogs->GetInt())
			g_pSM->LogMessage(myself, "Dropped %d removed point_viewcontrol from the SourceTV director", iNumCameras - iAlive);

		for (int i = iAlive; i < iNumCameras; i++)
			ppCameras[i] = NULL;

		iNumCameras = iAlive;
	}

	return iAlive;
}

DETOUR_DECL_MEMBER0(DETOUR_AnalyzeCameras, void)
{
	RemoveDeadFixedCameras(this);

	DETOUR_MEMBER_CALL(DETOUR_AnalyzeCameras)();
}

DETOUR_DECL_MEMBER2(DETOUR_StartFixedCameraShot, void, int, iCamera, int, iTarget)
{
	// iCamera comes from a hltv_rank_camera event up to tv_delay old: it can be past the end of a list that shrank since
	if (iCamera < 0 || iCamera >= RemoveDeadFixedCameras(this))
		return;

	DETOUR_MEMBER_CALL(DETOUR_StartFixedCameraShot)(iCamera, iTarget);
}

/* Fix the VScript functions TraceLineEx and TraceHull leaking every value they read from their table.
 * CSquirrelVM::GetValue references the Squirrel object, then hands out a copy of it for a Vector (or a string). Script_TraceLineEx
 * and Script_TraceHull never release that copy, and ReleaseValue couldn't drop the reference anyway: the copy doesn't know the object.
 * Each new Vector stays referenced until the map change, and the VM's reference table is rebuilt at once each time it doubles.
 * While one of the two functions runs, its values are read here so that both the reference and the copy can be released. */
#define SCRIPT_VARIANT_COPIED 0x01 // SV_FREE, public/vscript/variant.h
#define SCRIPT_VARIANT_HANDLE 31 // FIELD_HSCRIPT, public/vscript/variant.h
#define SCRIPT_OBJECT_NULL 0x01000001 // OT_NULL, squirrel.h
#define MAX_SCRIPT_TRACE_VALUES 6 // TraceHull reads start, end, hullmin, hullmax, mask and ignore

typedef script_object_t (*ScriptLookupObject_t)(void *pVM, const char *pszKey, void *hScope, bool bAddRef, bool bRawGet);
typedef bool (*ScriptConvertToVariant_t)(void *pSquirrelVM, script_object_t object, script_variant_t *pValue);
typedef void (*ScriptReleaseValue_t)(void *pVM, script_variant_t *pValue);
typedef uintptr_t (*ScriptReleaseObject_t)(void *pSquirrelVM, script_object_t *pObject);

ScriptLookupObject_t g_pScriptLookupObject = NULL;
ScriptConvertToVariant_t g_pScriptConvertToVariant = NULL;
ScriptReleaseValue_t g_pScriptReleaseValue = NULL;
ScriptReleaseObject_t g_pScriptReleaseObject = NULL;

struct ScriptTraceScope
{
	ScriptTraceScope() : pParent(pCurrent) { pCurrent = this; }

	~ScriptTraceScope()
	{
		pCurrent = pParent;

		for (int i = 0; i < iValues; i++)
			g_pScriptReleaseValue(pVM, &values[i]);
	}

	ScriptTraceScope *pParent;
	void *pVM = NULL;
	script_variant_t *pResult = NULL; // The trace function's only ScriptVariant_t, reused for every key
	script_variant_t values[MAX_SCRIPT_TRACE_VALUES] = {};
	int iValues = 0;

	static ScriptTraceScope *pCurrent;
};
ScriptTraceScope *ScriptTraceScope::pCurrent = NULL;

DETOUR_DECL_MEMBER3(DETOUR_ScriptGetValue, bool, void *, hScope, const char *, pszKey, script_variant_t *, pValue)
{
	ScriptTraceScope *pScope = ScriptTraceScope::pCurrent;

	if (!pScope)
		return DETOUR_MEMBER_CALL(DETOUR_ScriptGetValue)(hScope, pszKey, pValue);

	// Reading "start" is the first thing both functions do
	if (!pScope->pResult)
	{
		pScope->pVM = this;
		pScope->pResult = pValue;
	}

	// A metamethod of the table can run any script while the trace function reads it: leave the other callers alone
	if (pValue != pScope->pResult || pScope->iValues >= MAX_SCRIPT_TRACE_VALUES)
		return DETOUR_MEMBER_CALL(DETOUR_ScriptGetValue)(hScope, pszKey, pValue);

	// Same as CSquirrelVM::GetValue, into a variant that is released once the trace is done
	void *pSquirrelVM = *(void **)((uint8_t *)this + sizeof(void *));
	script_object_t object = g_pScriptLookupObject(this, pszKey, hScope, true, false);

	script_variant_t &value = pScope->values[pScope->iValues++];
	g_pScriptConvertToVariant(pSquirrelVM, object, &value);

	// A copy doesn't need the object anymore. Otherwise the variant holds the reference and ReleaseValue drops it.
	if (value.flags & SCRIPT_VARIANT_COPIED)
		g_pScriptReleaseObject(pSquirrelVM, &object);

	// The trace function only borrows the value: without the flag it can't free it. Handles are given without their type,
	// which isn't checked for "ignore", so that a ReleaseValue added there by a game update wouldn't release them twice.
	pValue->pData = value.pData;
	pValue->type = value.type == SCRIPT_VARIANT_HANDLE ? 0 : value.type;
	pValue->flags = 0;

	return object.type != SCRIPT_OBJECT_NULL;
}

DETOUR_DECL_STATIC1(DETOUR_ScriptTraceLineEx, bool, void *, hTable)
{
	ScriptTraceScope scope;
	return DETOUR_STATIC_CALL(DETOUR_ScriptTraceLineEx)(hTable);
}

DETOUR_DECL_STATIC1(DETOUR_ScriptTraceHull, bool, void *, hTable)
{
	ScriptTraceScope scope;
	return DETOUR_STATIC_CALL(DETOUR_ScriptTraceHull)(hTable);
}

bool FindScriptFunction(const char *pSymbol, void **ppAddress, char *error, size_t maxlength)
{
	void *pBinary = dlopen(VSCRIPT_BIN, RTLD_NOW);
	if (!pBinary)
	{
		snprintf(error, maxlength, "Could not dlopen %s", VSCRIPT_BIN);
		return false;
	}

	*ppAddress = memutils->ResolveSymbol(pBinary, pSymbol);
	dlclose(pBinary);

	if (!*ppAddress)
	{
		snprintf(error, maxlength, "Could not find %s in %s", pSymbol, VSCRIPT_BIN);
		return false;
	}

	return true;
}

const char *pszNonEdicts[] =
{
	"game_score",
	"game_text",
	"game_ui",
	"logic_auto",	// bruh
	"phys_thruster",
	"phys_keepupright",
	"player_speedmod",
	"player_weaponstrip",
	"point_clientcommand",
	"point_servercommand",
	"point_teleport",
};

DETOUR_DECL_MEMBER1(DETOUR_PostConstructor, void, const char *, szClassname)
{
	VPROF_ENTER_SCOPE("CSSFixes::DETOUR_PostConstructor");

	CBaseEntity *pEntity = (CBaseEntity *)this;

	static datamap_t *pMap = gamehelpers->GetDataMap(pEntity);
	static typedescription_t *td = gamehelpers->FindInDataMap(pMap, "m_iEFlags");
	static uint32 offset = td->fieldOffset[TD_OFFSET_NORMAL];

	if (strncasecmp(szClassname, "info_player_", 12) == 0)
	{
		// Spawnpoints don't need edicts...
		*(uint32 *)((intptr_t)pEntity + offset) |= (1<<9); // EFL_SERVER_ONLY

		// Only CT spawnpoints
		if (g_SvForceCTSpawn->GetInt() && strcasecmp(szClassname, "info_player_terrorist") == 0)
		{
			if (g_SvLogs->GetInt())
				g_pSM->LogMessage(myself, "Forcing CT spawn");

			szClassname = "info_player_counterterrorist";
		}

		DETOUR_MEMBER_CALL(DETOUR_PostConstructor)(szClassname);
		return;
	}

	// Remove edicts for a bunch of entities that REALLY don't need them
	for (int i = 0; i < sizeof(pszNonEdicts)/sizeof(*pszNonEdicts); i++)
	{
		if (!strcasecmp(szClassname, pszNonEdicts[i]))
			*(uint32 *)((intptr_t)pEntity + offset) |= (1<<9); // EFL_SERVER_ONLY
	}

	DETOUR_MEMBER_CALL(DETOUR_PostConstructor)(szClassname);

	VPROF_EXIT_SCOPE();
}

// Implementation for custom filter entities
DETOUR_DECL_MEMBER2(DETOUR_PassesFilterImpl, bool, CBaseEntity*, pCaller, CBaseEntity*, pEntity)
{
	CBaseEntity* pThisEnt = (CBaseEntity*)this;

	// filter_activator_context: filters activators based on whether they have a given context with a nonzero value
	// https://developer.valvesoftware.com/wiki/Filter_activator_context
	// Implemented here because CUtlVectors are not supported in sourcepawn
	if (!strcasecmp(gamehelpers->GetEntityClassname(pThisEnt), "filter_activator_context"))
	{
		static int m_ResponseContexts_offset = 0, m_iszResponseContext_offset = 0;

		if (!m_ResponseContexts_offset && !m_iszResponseContext_offset)
		{
			datamap_t *pDataMap = gamehelpers->GetDataMap(pEntity);
			sm_datatable_info_t info;

			// Both are CBaseEntity members, so the offsets will always be the same across different entity classes
			gamehelpers->FindDataMapInfo(pDataMap, "m_ResponseContexts", &info);
			m_ResponseContexts_offset = info.actual_offset;

			gamehelpers->FindDataMapInfo(pDataMap, "m_iszResponseContext", &info);
			m_iszResponseContext_offset = info.actual_offset;
		}

		CUtlVector<ResponseContext_t> vecResponseContexts;
		vecResponseContexts = *(CUtlVector<ResponseContext_t>*)((uint8_t*)pEntity + m_ResponseContexts_offset);

		const char *szFilterContext = (*(string_t*)((uint8_t*)pThisEnt + m_iszResponseContext_offset)).ToCStr();
		const char *szContext;
		int iContextValue;

		for (int i = 0; i < vecResponseContexts.Count(); i++)
		{
			szContext = vecResponseContexts[i].m_iszName.ToCStr();
			iContextValue = atoi(vecResponseContexts[i].m_iszValue.ToCStr());

			if (!strcasecmp(szFilterContext, szContext) && iContextValue > 0)
				return true;
		}

		return false;
	}

	// CBaseFilter::PassesFilterImpl just returns true so no need to call it
	return true;
}

// Switch new entity classnames to ones that can be instantiated while keeping the classname keyvalue intact so it can be used later
DETOUR_DECL_STATIC2(DETOUR_CreateEntityByName, CBaseEntity*, const char*, className, int, iForceEdictIndex)
{
	VPROF_ENTER_SCOPE("CSSFixes::DETOUR_CreateEntityByName");

	// Nice of valve to expose CBaseFilter as filter_base :)
	if (strcasecmp(className, "filter_activator_context") == 0)
		className = "filter_base";

	CBaseEntity *pEntity = DETOUR_STATIC_CALL(DETOUR_CreateEntityByName)(className, iForceEdictIndex);

	VPROF_EXIT_SCOPE();

	return pEntity;
}

DETOUR_DECL_MEMBER2(DETOUR_KeyValue, bool, const char *, szKeyName, const char *, szValue)
{
	VPROF_ENTER_SCOPE("CSSFixes::DETOUR_KeyValue");

	CBaseEntity *pEntity = (CBaseEntity *)this;

	// Fix crash bug in engine
	if (strcasecmp(szKeyName, "angle") == 0)
		szKeyName = "angles";
	else if (g_SvForceCTSpawn->GetInt() && strcasecmp(szKeyName, "classname") == 0 && strcasecmp(szValue, "info_player_terrorist") == 0)
	{
		if (g_SvLogs->GetInt())
			g_pSM->LogMessage(myself, "Forcing CT spawn");

		// Only CT spawnpoints
		szValue = "info_player_counterterrorist";
	}
	else if (g_SvForceCTSpawn->GetInt() && (strcasecmp(szKeyName, "teamnum") == 0 || strcasecmp(szKeyName, "teamnum") == 0))
	{
		const char *pClassname = gamehelpers->GetEntityClassname(pEntity);

		if (g_SvLogs->GetInt())
			g_pSM->LogMessage(myself, "Forcing CT buyzone");

		// All buyzones should be CT buyzones
		if (pClassname && strcasecmp(pClassname, "func_buyzone") == 0)
			szValue = "3";
	}
	else if (strcasecmp(szKeyName, "absvelocity") == 0)
	{
		static int m_AbsVelocity_offset = 0;

		if (!m_AbsVelocity_offset)
		{
			datamap_t *pDataMap = gamehelpers->GetDataMap(pEntity);
			sm_datatable_info_t info;

			gamehelpers->FindDataMapInfo(pDataMap, "m_vecAbsVelocity", &info);
			m_AbsVelocity_offset = info.actual_offset;
		}

		float tmp[3];
		UTIL_StringToVector(tmp, szValue);

		Vector *vecAbsVelocity = (Vector*)((uint8_t*)pEntity + m_AbsVelocity_offset);
		vecAbsVelocity->Init(tmp[0], tmp[1], tmp[2]);
	}

	bool bHandled = DETOUR_MEMBER_CALL(DETOUR_KeyValue)(szKeyName, szValue);

	VPROF_EXIT_SCOPE();

	return bHandled;
}

/* Ignore players in +USE trace */
bool g_InFindUseEntity = false;
DETOUR_DECL_MEMBER0(DETOUR_FindUseEntity, CBaseEntity *)
{
	// Signal CTraceFilterSimple that we are in FindUseEntity
	g_InFindUseEntity = true;
	CBaseEntity *pEntity = DETOUR_MEMBER_CALL(DETOUR_FindUseEntity)();
	g_InFindUseEntity = false;
	return pEntity;
}
DETOUR_DECL_MEMBER3(DETOUR_CTraceFilterSimple, void, const IHandleEntity *, passedict, int, collisionGroup, ShouldHitFunc_t, pExtraShouldHitFunc)
{
	DETOUR_MEMBER_CALL(DETOUR_CTraceFilterSimple)(passedict, collisionGroup, pExtraShouldHitFunc);

	// If we're in FindUseEntity right now then switch out the VTable
	if (g_InFindUseEntity)
		*(uintptr_t *)this = g_CTraceFilterNoNPCsOrPlayer;
}

/* Make bullets ignore teammates */
char *g_pPhysboxToClientMap = NULL;
bool g_InFireBullets = false;
int g_FireBulletPlayerTeam = 0;
SH_DECL_HOOK2(CTraceFilterSkipTwoEntities, ShouldHitEntity, SH_NOATTRIB, 0, bool, IHandleEntity *, int);
SH_DECL_HOOK2(CTraceFilterSimple, ShouldHitEntity, SH_NOATTRIB, 0, bool, IHandleEntity *, int);
bool ShouldHitEntity(IHandleEntity *pHandleEntity, int contentsMask)
{
	if (!g_InFireBullets)
		RETURN_META_VALUE(MRES_IGNORED, true);

	if (META_RESULT_ORIG_RET(bool) == false)
		RETURN_META_VALUE(MRES_IGNORED, false);

	IServerUnknown *pUnk = (IServerUnknown *)pHandleEntity;
	CBaseHandle hndl = pUnk->GetRefEHandle();
	int index = hndl.GetEntryIndex();

	int iTeam = 0;

	if (index > g_iMaxPlayers && g_pPhysboxToClientMap && index < 2048)
		index = g_pPhysboxToClientMap[index];

	if (index >= -3 && index <= -1)
		iTeam = -index;
	else if (index < 1 || index > g_iMaxPlayers)
		RETURN_META_VALUE(MRES_IGNORED, true);

	char lifeState = 0;
	if (!iTeam)
	{
		IGamePlayer *pPlayer = playerhelpers->GetGamePlayer(index);
		if (!pPlayer || !pPlayer->GetEdict())
			RETURN_META_VALUE(MRES_IGNORED, true);

		IPlayerInfo *pInfo = pPlayer->GetPlayerInfo();
		if (!pInfo)
			RETURN_META_VALUE(MRES_IGNORED, true);

		iTeam = pInfo->GetTeamIndex();

		static int offset = 0;
		if (!offset)
		{
			sm_sendprop_info_t spi;
			if (!gamehelpers->FindSendPropInfo("CBasePlayer", "m_lifeState", &spi))
				RETURN_META_VALUE(MRES_IGNORED, true);

			offset = spi.actual_offset;
		}

		lifeState = *(char *)((uint8_t *)pHandleEntity + offset);
	}

	if (iTeam == g_FireBulletPlayerTeam || lifeState != 0)
		RETURN_META_VALUE(MRES_SUPERCEDE, false);

	RETURN_META_VALUE(MRES_IGNORED, true);
}

DETOUR_DECL_STATIC9(DETOUR_FireBullets, void, int, iPlayerIndex, const Vector *, vOrigin, const QAngle *, vAngles, int, iWeaponID, int, iMode, int, iSeed, float, flSpread, float, _f1, float, _f2)
{
	if (iPlayerIndex <= 0 || iPlayerIndex > playerhelpers->GetMaxClients())
		return DETOUR_STATIC_CALL(DETOUR_FireBullets)(iPlayerIndex, vOrigin, vAngles, iWeaponID, iMode, iSeed, flSpread, _f1, _f2);

	IGamePlayer *pPlayer = playerhelpers->GetGamePlayer(iPlayerIndex);
	if (!pPlayer || !pPlayer->GetEdict())
		return DETOUR_STATIC_CALL(DETOUR_FireBullets)(iPlayerIndex, vOrigin, vAngles, iWeaponID, iMode, iSeed, flSpread, _f1, _f2);

	IPlayerInfo *pInfo = pPlayer->GetPlayerInfo();
	if (!pInfo)
		return DETOUR_STATIC_CALL(DETOUR_FireBullets)(iPlayerIndex, vOrigin, vAngles, iWeaponID, iMode, iSeed, flSpread, _f1, _f2);

	g_FireBulletPlayerTeam = pInfo->GetTeamIndex();

	g_InFireBullets = true;
	DETOUR_STATIC_CALL(DETOUR_FireBullets)(iPlayerIndex, vOrigin, vAngles, iWeaponID, iMode, iSeed, flSpread, _f1, _f2);
	g_InFireBullets = false;
}

DETOUR_DECL_MEMBER1(DETOUR_SwingOrStab, bool, bool, bStab)
{
	static int offset = 0;
	if (!offset)
	{
		IServerUnknown *pUnk = (IServerUnknown *)this;
		IServerNetworkable *pNet = pUnk->GetNetworkable();

		if (!UTIL_ContainsDataTable(pNet->GetServerClass()->m_pTable, "DT_BaseCombatWeapon"))
			return DETOUR_MEMBER_CALL(DETOUR_SwingOrStab)(bStab);

		sm_sendprop_info_t spi;
		if (!gamehelpers->FindSendPropInfo("CBaseCombatWeapon", "m_hOwnerEntity", &spi))
			return DETOUR_MEMBER_CALL(DETOUR_SwingOrStab)(bStab);

		offset = spi.actual_offset;
	}

	CBaseHandle &hndl = *(CBaseHandle *)((uint8_t *)this + offset);

	edict_t *pEdict = gamehelpers->GetHandleEntity(hndl);
	if (!pEdict)
		return DETOUR_MEMBER_CALL(DETOUR_SwingOrStab)(bStab);

	IGamePlayer *pPlayer = playerhelpers->GetGamePlayer(pEdict);
	if (!pPlayer || !pPlayer->GetEdict())
		return DETOUR_MEMBER_CALL(DETOUR_SwingOrStab)(bStab);

	IPlayerInfo *pInfo = pPlayer->GetPlayerInfo();
	if (!pInfo)
		return DETOUR_MEMBER_CALL(DETOUR_SwingOrStab)(bStab);

	g_FireBulletPlayerTeam = pInfo->GetTeamIndex();

	g_InFireBullets = true;
	bool bRet = DETOUR_MEMBER_CALL(DETOUR_SwingOrStab)(bStab);
	g_InFireBullets = false;

	return bRet;
}

cell_t PhysboxToClientMap(IPluginContext *pContext, const cell_t *params)
{
	if (params[2])
		pContext->LocalToPhysAddr(params[1], (cell_t **)&g_pPhysboxToClientMap);
	else
		g_pPhysboxToClientMap = NULL;

	return 0;
}

bool CSSFixes::SDK_OnLoad(char *error, size_t maxlength, bool late)
{
	AutoExecConfig(g_pCVar, true);

	srand((unsigned int)time(NULL));

	g_iMaxPlayers = playerhelpers->GetMaxClients();

	char conf_error[255] = "";
	if (!gameconfs->LoadGameConfigFile("CSSFixes.games", &g_pGameConf, conf_error, sizeof(conf_error)))
	{
		if (conf_error[0])
			snprintf(error, maxlength, "Could not read CSSFixes.games.txt: %s", conf_error);

		return false;
	}

	CDetourManager::Init(g_pSM->GetScriptingEngine(), g_pGameConf);

	g_pDetour_InputTestActivator = DETOUR_CREATE_MEMBER(DETOUR_InputTestActivator, "CBaseFilter_InputTestActivator");
	if (g_pDetour_InputTestActivator == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for CBaseFilter_InputTestActivator");
		SDK_OnUnload();
		return false;
	}

	g_pDetour_PostConstructor = DETOUR_CREATE_MEMBER(DETOUR_PostConstructor, "CBaseEntity_PostConstructor");
	if (g_pDetour_PostConstructor == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for CBaseEntity_PostConstructor");
		SDK_OnUnload();
		return false;
	}

	g_pDetour_CreateEntityByName = DETOUR_CREATE_STATIC(DETOUR_CreateEntityByName, "CreateEntityByName");
	if (g_pDetour_CreateEntityByName == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for CreateEntityByName");
		SDK_OnUnload();
		return false;
	}

	g_pDetour_PassesFilterImpl = DETOUR_CREATE_MEMBER(DETOUR_PassesFilterImpl, "CBaseFilter_PassesFilterImpl");
	if (g_pDetour_PassesFilterImpl == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for CBaseFilter_PassesFilterImpl");
		SDK_OnUnload();
		return false;
	}

	g_pDetour_FindUseEntity = DETOUR_CREATE_MEMBER(DETOUR_FindUseEntity, "CBasePlayer_FindUseEntity");
	if (g_pDetour_FindUseEntity == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for CBasePlayer_FindUseEntity");
		SDK_OnUnload();
		return false;
	}

	g_pDetour_CTraceFilterSimple = DETOUR_CREATE_MEMBER(DETOUR_CTraceFilterSimple, "CTraceFilterSimple_CTraceFilterSimple");
	if (g_pDetour_CTraceFilterSimple == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for CTraceFilterSimple_CTraceFilterSimple");
		SDK_OnUnload();
		return false;
	}

	g_pDetour_KeyValue = DETOUR_CREATE_MEMBER(DETOUR_KeyValue, "CBaseEntity_KeyValue");
	if (g_pDetour_KeyValue == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for CBaseEntity_KeyValue");
		SDK_OnUnload();
		return false;
	}

	g_pDetour_FireBullets = DETOUR_CREATE_STATIC(DETOUR_FireBullets, "FX_FireBullets");
	if (g_pDetour_FireBullets == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for FX_FireBullets");
		SDK_OnUnload();
		return false;
	}

	g_pDetour_SwingOrStab = DETOUR_CREATE_MEMBER(DETOUR_SwingOrStab, "CKnife_SwingOrStab");
	if (g_pDetour_SwingOrStab == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for CKnife_SwingOrStab");
		SDK_OnUnload();
		return false;
	}

	g_pDetour_VariantSet = DETOUR_CREATE_MEMBER(DETOUR_VariantSet, "variant_t_Set");
	if (g_pDetour_VariantSet == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for variant_t_Set");
		SDK_OnUnload();
		return false;
	}

	if (!g_pGameConf->GetMemSig("CGlobalEntityList_FindEntityByClassname", (void **)(&g_pFindEntityByClassname)) || !g_pFindEntityByClassname)
	{
		snprintf(error, maxlength, "Failed to find CGlobalEntityList_FindEntityByClassname");
		SDK_OnUnload();
		return false;
	}

	if (!g_pGameConf->GetMemSig("gEntList", &g_pEntityList) || !g_pEntityList)
	{
		snprintf(error, maxlength, "Failed to find gEntList");
		SDK_OnUnload();
		return false;
	}

	if (!g_pGameConf->GetOffset("CHLTVDirector::m_nNumFixedCameras", &g_iNumFixedCamerasOffset) ||
		!g_pGameConf->GetOffset("CHLTVDirector::m_pFixedCameras", &g_iFixedCamerasOffset))
	{
		snprintf(error, maxlength, "Failed to find the CHLTVDirector camera list offsets");
		SDK_OnUnload();
		return false;
	}

	g_pDetour_AnalyzeCameras = DETOUR_CREATE_MEMBER(DETOUR_AnalyzeCameras, "CHLTVDirector_AnalyzeCameras");
	if (g_pDetour_AnalyzeCameras == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for CHLTVDirector_AnalyzeCameras");
		SDK_OnUnload();
		return false;
	}

	g_pDetour_StartFixedCameraShot = DETOUR_CREATE_MEMBER(DETOUR_StartFixedCameraShot, "CHLTVDirector_StartFixedCameraShot");
	if (g_pDetour_StartFixedCameraShot == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for CHLTVDirector_StartFixedCameraShot");
		SDK_OnUnload();
		return false;
	}

	void *pScriptGetValue = NULL;
	if (!FindScriptFunction("_ZN11CSquirrelVM8GetValueEP9HSCRIPT__PKcP12CVariantBaseI24CVariantDefaultAllocatorE", &pScriptGetValue, error, maxlength) ||
		!FindScriptFunction("_ZN11CSquirrelVM12LookupObjectEPKcP9HSCRIPT__bb", (void **)(&g_pScriptLookupObject), error, maxlength) ||
		!FindScriptFunction("_ZN11CSquirrelVM16ConvertToVariantEP4SQVM11tagSQObjectP12CVariantBaseI24CVariantDefaultAllocatorE", (void **)(&g_pScriptConvertToVariant), error, maxlength) ||
		!FindScriptFunction("_ZN11CSquirrelVM12ReleaseValueER12CVariantBaseI24CVariantDefaultAllocatorE", (void **)(&g_pScriptReleaseValue), error, maxlength) ||
		!FindScriptFunction("sq_release", (void **)(&g_pScriptReleaseObject), error, maxlength))
	{
		SDK_OnUnload();
		return false;
	}

	g_pDetour_ScriptGetValue = CDetourManager::CreateDetour(GET_MEMBER_CALLBACK(DETOUR_ScriptGetValue), GET_MEMBER_TRAMPOLINE(DETOUR_ScriptGetValue), pScriptGetValue);
	if (g_pDetour_ScriptGetValue == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for CSquirrelVM::GetValue");
		SDK_OnUnload();
		return false;
	}

	g_pDetour_ScriptTraceLineEx = DETOUR_CREATE_STATIC(DETOUR_ScriptTraceLineEx, "Script_TraceLineEx");
	if (g_pDetour_ScriptTraceLineEx == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for Script_TraceLineEx");
		SDK_OnUnload();
		return false;
	}

	g_pDetour_ScriptTraceHull = DETOUR_CREATE_STATIC(DETOUR_ScriptTraceHull, "Script_TraceHull");
	if (g_pDetour_ScriptTraceHull == NULL)
	{
		snprintf(error, maxlength, "Could not create detour for Script_TraceHull");
		SDK_OnUnload();
		return false;
	}

	g_pDetour_InputTestActivator->EnableDetour();
	g_pDetour_PostConstructor->EnableDetour();
	g_pDetour_CreateEntityByName->EnableDetour();
	g_pDetour_PassesFilterImpl->EnableDetour();
	g_pDetour_FindUseEntity->EnableDetour();
	g_pDetour_CTraceFilterSimple->EnableDetour();
	g_pDetour_KeyValue->EnableDetour();
	g_pDetour_FireBullets->EnableDetour();
	g_pDetour_SwingOrStab->EnableDetour();
	g_pDetour_VariantSet->EnableDetour();
	g_pDetour_AnalyzeCameras->EnableDetour();
	g_pDetour_StartFixedCameraShot->EnableDetour();
	g_pDetour_ScriptGetValue->EnableDetour();
	g_pDetour_ScriptTraceLineEx->EnableDetour();
	g_pDetour_ScriptTraceHull->EnableDetour();

	// The offset between the vtable address of a class and the first function is 8 in x86 and 16 in x64
	int vtable_offset = 8;
#if defined KE_ARCH_X64
	vtable_offset = 16;
#endif

	// Find VTable for CTraceFilterSkipTwoEntities
	uintptr_t pCTraceFilterSkipTwoEntities;
	if (!g_pGameConf->GetMemSig("CTraceFilterSkipTwoEntities", (void **)(&pCTraceFilterSkipTwoEntities)) || !pCTraceFilterSkipTwoEntities)
	{
		snprintf(error, maxlength, "Failed to find CTraceFilterSkipTwoEntities.\n");
		SDK_OnUnload();
		return false;
	}
	// First function in VTable
	g_CTraceFilterSkipTwoEntities = (CTraceFilterSkipTwoEntities *)(pCTraceFilterSkipTwoEntities + vtable_offset);

	// Find VTable for CTraceFilterSimple
	uintptr_t pCTraceFilterSimple;
	if (!g_pGameConf->GetMemSig("CTraceFilterSimple", (void **)(&pCTraceFilterSimple)) || !pCTraceFilterSimple)
	{
		snprintf(error, maxlength, "Failed to find CTraceFilterSimple.\n");
		SDK_OnUnload();
		return false;
	}
	// First function in VTable
	g_CTraceFilterSimple = (CTraceFilterSimple *)(pCTraceFilterSimple + vtable_offset);

	// Find VTable for CTraceFilterNoNPCsOrPlayer
	uintptr_t pCTraceFilterNoNPCsOrPlayer;
	if (!g_pGameConf->GetMemSig("CTraceFilterNoNPCsOrPlayer", (void **)(&pCTraceFilterNoNPCsOrPlayer)) || !pCTraceFilterNoNPCsOrPlayer)
	{
		snprintf(error, maxlength, "Failed to find CTraceFilterNoNPCsOrPlayer.\n");
		SDK_OnUnload();
		return false;
	}
	// First function in VTable
	g_CTraceFilterNoNPCsOrPlayer = pCTraceFilterNoNPCsOrPlayer + vtable_offset;

	g_SH_SkipTwoEntitiesShouldHitEntity = SH_ADD_DVPHOOK(CTraceFilterSkipTwoEntities, ShouldHitEntity, g_CTraceFilterSkipTwoEntities, SH_STATIC(ShouldHitEntity), true);
	g_SH_SimpleShouldHitEntity = SH_ADD_DVPHOOK(CTraceFilterSimple, ShouldHitEntity, g_CTraceFilterSimple, SH_STATIC(ShouldHitEntity), true);

	bool bSuccess = true;

	gs_Patches = {
		// 0: game_ui should not apply FL_ONTRAIN flag, else client prediction turns off
		{
			"_ZN7CGameUI5ThinkEv",
#if defined KE_ARCH_X86
			// ja <skip>; sub esp, 8; push 0x10 (FL_ONTRAIN); push esi; call CBaseEntity::AddFlag -> NOP the call (CS:S build 11345315)
			(unsigned char *)"\x0F\x87\x2A\x2A\x2A\x2A\x83\xEC\x08\x6A\x10\x56\xE8\x2A\x2A\x2A\x2A",
			"xx????xxxxxxx????",
			(unsigned char *)"\x0F\x87\x2A\x2A\x2A\x2A\x83\xEC\x08\x6A\x10\x56\x90\x90\x90\x90\x90",
			"------------+++++",
#elif defined KE_ARCH_X64
			// ja <skip>; mov esi, 0x10 (FL_ONTRAIN); mov rdi, r12; call CBaseEntity::AddFlag -> NOP the call (CS:S build 11345315)
			(unsigned char *)"\x0F\x87\x2A\x2A\x2A\x2A\xBE\x10\x00\x00\x00\x4C\x89\xE7\xE8\x2A\x2A\x2A\x2A",
			"xx????xxxxxxxxx????",
			(unsigned char *)"\x0F\x87\x2A\x2A\x2A\x2A\xBE\x10\x00\x00\x00\x4C\x89\xE7\x90\x90\x90\x90\x90",
			"--------------+++++",
#endif
			SERVER_BIN
		},
		// 1: player_speedmod should not turn off flashlight
		{
			"_ZN17CMovementSpeedMod13InputSpeedModER11inputdata_t",
#if defined KE_ARCH_X86
			// jne <FlashlightTurnOff vcall>; sub esp, 0xC; push [ebp+8]; call GetDisabledButtonMask; add esp, 0x10; or [esi+m_afButtonDisabled], eax (CS:S build 11345315)
			(unsigned char *)"\x0F\x85\x2A\x2A\x2A\x2A\x83\xEC\x0C\xFF\x75\x08\xE8\x2A\x2A\x2A\x2A\x83\xC4\x10\x09\x86",
			"xx????xxxxxxx????xxxxx",
			(unsigned char *)"\x90\x90\x90\x90\x90\x90\x83\xEC\x0C\xFF\x75\x08\xE8\x2A\x2A\x2A\x2A\x83\xC4\x10\x09\x86",
			"++++++----------------",
#elif defined KE_ARCH_X64
			(unsigned char *)"\x0F\x85\x2A\x2A\x2A\x2A\x4C\x89\xEF\xE8\x0C\xFF\xFF\xFF\x41\x09",
			"xx????xxxx????xx",
			(unsigned char *)"\x90\x90\x90\x90\x90\x90\x4C\x89\xEF\xE8\x0C\xFF\xFF\xFF\x41\x09",
			"++++++----------",
#endif
			SERVER_BIN
		},
		// 5: disable alive check in point_viewcontrol->Disable
		{
			"_ZN14CTriggerCamera7DisableEv",
#if defined KE_ARCH_X86
			// je <end> after m_hPlayer->IsAlive(); test byte ptr [esi+m_spawnflags], 0x20; jne (CS:S build 11345315)
			(unsigned char *)"\x0F\x84\x2A\x2A\x2A\x2A\xF6\x86\x2A\x2A\x2A\x2A\x20\x0F\x85",
			"xx????xx????xxx",
			(unsigned char *)"\x90\x90\x90\x90\x90\x90\xF6\x86\x2A\x2A\x2A\x2A\x20\x0F\x85",
			"++++++---------",
#elif defined KE_ARCH_X64
			// je <end> after m_hPlayer->IsAlive(); test byte ptr [rbx+m_spawnflags], 0x20; jne (CS:S build 11345315)
			(unsigned char *)"\x0F\x84\x2A\x2A\x2A\x2A\xF6\x83\x2A\x2A\x2A\x2A\x20\x0F\x85",
			"xx????xx????xxx",
			(unsigned char *)"\x90\x90\x90\x90\x90\x90\xF6\x83\x2A\x2A\x2A\x2A\x20\x0F\x85",
			"++++++---------",
#endif
			SERVER_BIN
		},
		// 6: disable player->m_takedamage = DAMAGE_NO in point_viewcontrol->Enable
		{
			"_ZN14CTriggerCamera6EnableEv",
#if defined KE_ARCH_X86
			// mov byte ptr [edi+0xFD], 0 (m_takedamage = DAMAGE_NO); mov eax, [esi+m_spawnflags] (CS:S build 11345315)
			(unsigned char *)"\xC6\x87\xFD\x00\x00\x00\x00\x8B\x86",
			"xxxxxxxxx",
			(unsigned char *)"\x90\x90\x90\x90\x90\x90\x90\x8B\x86",
			"+++++++--",
#elif defined KE_ARCH_X64
			// mov byte ptr [r12+0x191], 0 (m_takedamage = DAMAGE_NO) (CS:S build 11345315)
			(unsigned char *)"\x41\xC6\x84\x24\x91\x01\x00\x00\x00",
			"xxxxxxxxx",
			(unsigned char *)"\x90\x90\x90\x90\x90\x90\x90\x90\x90",
			"+++++++++",
#endif
			SERVER_BIN,
			0x600
		},
		// 7: disable player->m_takedamage = m_nOldTakeDamage in point_viewcontrol->Disable
		{
			"_ZN14CTriggerCamera7DisableEv",
#if defined KE_ARCH_X86
			// je <skip> (m_nOldTakeDamage == m_takedamage); mov edx, [edi]; lea ecx, [ebx+x]; mov edx, [edx+0x208]; cmp edx, ecx; jne -> jmp (CS:S build 11345315)
			(unsigned char *)"\x74\x1C\x8B\x17\x8D\x8B\x2A\x2A\x2A\x2A\x8B\x92\x08\x02\x00\x00\x39\xCA\x0F\x85",
			"x?xxxx????xxxxxxxxxx",
			(unsigned char *)"\xEB\x1C\x8B\x17\x8D\x8B\x2A\x2A\x2A\x2A\x8B\x92\x08\x02\x00\x00\x39\xCA\x0F\x85",
			"+-------------------",
#elif defined KE_ARCH_X64
			// je <skip> (m_nOldTakeDamage == m_takedamage); mov rax, [r12]; lea rdx, [rip+x]; mov rax, [rax+0x410] -> jmp (CS:S build 11345315)
			(unsigned char *)"\x74\x23\x49\x8B\x04\x24\x48\x8D\x15\x2A\x2A\x2A\x2A\x48\x8B\x80\x10\x04\x00\x00",
			"x?xxxxxxx????xxxxxxx",
			(unsigned char *)"\xEB\x23\x49\x8B\x04\x24\x48\x8D\x15\x2A\x2A\x2A\x2A\x48\x8B\x80\x10\x04\x00\x00",
			"+-------------------",
#endif
			SERVER_BIN
		},
		// 8: userinfo stringtable don't write fakeclient field
		{
			"_ZN11CBaseClient12FillUserInfoER13player_info_s",
#if defined KE_ARCH_X86
			// movzx eax, byte ptr [esi+0x1F0]; mov byte ptr [edx+0x6C], al (fakeplayer) -> NOP the store (CS:S build 11345315)
			(unsigned char *)"\x0F\xB6\x86\x2A\x2A\x2A\x2A\x88\x42\x6C",
			"xxx????xxx",
			(unsigned char *)"\x0F\xB6\x86\x2A\x2A\x2A\x2A\x90\x90\x90",
			"-------+++",
#elif defined KE_ARCH_X64
			(unsigned char *)"\x41\x88\x44\x24\x6C",
			"xxxxx",
			(unsigned char *)"\x90\x90\x90\x90\x90",
			"+++++",
#endif
			ENGINE_BIN
		},
		// 10: fix server lagging resulting from too many ConMsgs due to packet spam
		{
			"_ZN8CNetChan19ProcessPacketHeaderEP11netpacket_s",
#if defined KE_ARCH_X86
			(unsigned char *)"\x05\xA0\x00\x00\x00\xFF\x75\x2A\x53\x50\x8B\x5D\x2A\x8D\x83\x2A\x2A\x2A\x2A\x50\xE8\x2A\x2A\x2A\x2A", // Pattern for first ConMsg call (CS:S build 11345315).
			"xxxxxxx?xxxx?xx????xx????",
#elif defined KE_ARCH_X64
			(unsigned char *)"\x31\xC0\x4C\x89\x45\xA8\x44\x89\x4D\xB0\xE8\x2A\x2A\x2A\x2A", // Pattern for first ConMsg call (CS:S build 11345315).
			"xxxxxxxxxxx????",
#endif
			(unsigned char *)"\x90\x90\x90\x90\x90",
			"+++++",
			ENGINE_BIN,
			0x7d1, 100,
			true
		},
		// 11: fix server lagging resulting from too many ConMsgs due to packet spam
		{
			"_Z11NET_GetLongiP11netpacket_s",
#if defined KE_ARCH_X86
			(unsigned char *)"\x83\xC4\x0C\x50\x8B\x55\x2A\x8D\x83\x2A\x2A\x2A\x2A\xFF\xB2\x2A\x2A\x2A\x2A\x50\xE8\x2A\x2A\x2A\x2A", // Pattern for first Msg call (CS:S build 11345315).
			"xxxxxx?xx????xx????xx????",
#elif defined KE_ARCH_X64
			(unsigned char *)"\xE8\x2A\x2A\x2A\x2A\x41\x8B\x2A\x2A\x2A\x2A\x2A\x48\x8D\x2A\x2A\x2A\x2A\x2A\x48\x89\xC2\x31\xC0\xE8\x2A\x2A\x2A\x2A", // Pattern for first Msg call.
			"x????xx?????xx?????xxxxxx????",
#endif
			(unsigned char *)"\x90\x90\x90\x90\x90",
			"+++++",
			ENGINE_BIN,
			0x800, 100,
			true
		},
		// 13: CTriggerCamera::FollowTarget: Don't early return when the player handle is null
		{
			"_ZN14CTriggerCamera12FollowTargetEv",
#if defined KE_ARCH_X86
			// test esi, esi (m_hPlayer); je <ret>; lea edx, [ebx+g_pEntityList]; cmp esi, -1 (CS:S build 11345315)
			(unsigned char *)"\x85\xF6\x0F\x84\x2A\x2A\x2A\x2A\x8D\x93\x2A\x2A\x2A\x2A\x83\xFE\xFF",
			"xxxx????xx????xxx",
			(unsigned char *)"\x85\xF6\x90\x90\x90\x90\x90\x90\x8D\x93\x2A\x2A\x2A\x2A\x83\xFE\xFF",
			"--++++++---------",
#elif defined KE_ARCH_X64
			// test edx, edx; je <ret>; push rbp; movzx eax, dx: the m_hPlayer check now sits before the prologue (CS:S build 11345315)
			(unsigned char *)"\x85\xD2\x0F\x84\x2A\x2A\x2A\x2A\x55\x0F\xB7\xC2",
			"xxxx????xxxx",
			(unsigned char *)"\x85\xD2\x90\x90\x90\x90\x90\x90\x55\x0F\xB7\xC2",
			"--++++++----",
#endif
			SERVER_BIN
		},
		// 14: CGameMovement::LadderMove NOP out player->SetGravity( 0 );
		{
			// Since CS:S build 11345315 LadderMove is no longer split into a .part.0 clone: scan it directly
			// (the store is at +0x510 on x86, +0x4B0 on x86_64).
			"_ZN13CGameMovement10LadderMoveEv",
#if defined KE_ARCH_X86
			// mov dword ptr [edi+0x2A4], 0 (m_flGravity = 0) (CS:S build 11345315)
			(unsigned char *)"\xC7\x87\xA4\x02\x00\x00\x00\x00\x00\x00",
			"xxxxxxxxxx",
			(unsigned char *)"\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90",
			"++++++++++",
#elif defined KE_ARCH_X64
			(unsigned char *)"\x41\xC7\x84\x24\x98\x03\x00\x00\x00\x00\x00\x00",
			"xxxx????xxxx",
			(unsigned char *)"\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90",
			"++++++++++++",
#endif
			SERVER_BIN,
			0x600
		},
		// 15: bool CZipPackFile::Prepare( int64 fileLen, int64 nFileOfs )
		// NOPs out lookup.m_hFileName = m_fs->FindOrAddFileName( tmpString ); Line 768
		// Stops both CUtlLinkedList overflow! (exhausted memory allocator) and CUtlLinkedList overflow! (exhausted index range) errors
		// This avoids crashing due to loading over 65k strings into stringpool. Custom assets in maps lead towards the limit. jenz - December 2023
		{
			"_ZN12CZipPackFile7PrepareExx",
#if defined KE_ARCH_X86
			(unsigned char *)"\x8B\x10\x57\x50\xFF\x92\x8C\x00\x00\x00",
			"xxxxxx????",
			(unsigned char *)"\x8B\x10\x57\x50\x31\xC0\x90\x90\x90\x90",
			"----++++++",
#elif defined KE_ARCH_X64
			// mov rsi, r12; mov rax, [rdi]; call [rax+0x118] (FindOrAddFileName) -> xor rax, rax (CS:S build 11345315)
			(unsigned char *)"\x4C\x89\xE6\x48\x8B\x07\xFF\x90\x2A\x2A\x2A\x2A",
			"xxxxxxxx????",
			(unsigned char *)"\x4C\x89\xE6\x48\x8B\x07\x48\x31\xC0\x90\x90\x90",
			"------++++++",
#endif
			DEDICATED_BIN,
			0x600
		},
		// 16: Remove filename handle check in CZipPackFile::GetFileInfo that breaks loading mixed case files in bsp pakfiles
		// This is patched in conjunction with patch 15 to prevent physics collisions from not being loaded
		{
			"_ZN12CZipPackFile11GetFileInfoEPKcRiRxS2_S2_Rt",
#if defined KE_ARCH_X86
			// cmp [ecx+0x18], edi (m_hFileName != lookup handle); jne <return false>; mov edx, [ecx] (CS:S build 11345315)
			(unsigned char *)"\x39\x79\x18\x75\x2A\x8B\x11",
			"xxxx?xx",
			(unsigned char *)"\x39\x79\x18\x90\x90\x8B\x11",
			"---++--",
#elif defined KE_ARCH_X64
			// cmp [rsi+0x18], rdi (m_hFileName != lookup handle); jne <return false>; mov edx, [rsi] (CS:S build 11345315)
			(unsigned char *)"\x48\x39\x7E\x18\x75\x2A\x8B\x16",
			"xxxxx?xx",
			(unsigned char *)"\x48\x39\x7E\x18\x90\x90\x8B\x16",
			"----++--",
#endif
			DEDICATED_BIN
		},
		// 17: void CBaseGrenade::Explode( trace_t *pTrace, int bitsDamageType ) NOP out UTIL_DecalTrace( pTrace, "Scorch" ); to stop grenades from causing
		// "Too many indices for index buffer. Tell a programmer". Grenades cause decals on too many faces for the client to handle.
		{
			"_ZN12CBaseGrenade7ExplodeEP10CGameTracei",
#if defined KE_ARCH_X86
			// add esp, 0x18; push eax ("Scorch"); push [ebp+0xC]; call UTIL_DecalTrace; lea eax, [esi+x]; add esp, 0x10; push 0; push 0 (CS:S build 11345315)
			(unsigned char *)"\x83\xC4\x18\x50\xFF\x75\x0C\xE8\x2A\x2A\x2A\x2A\x8D\x86\x2A\x2A\x2A\x2A\x83\xC4\x10\x6A\x00\x6A\x00",
			"xxxxxxxx????xx????xxxxxxx",
			(unsigned char *)"\x83\xC4\x18\x50\xFF\x75\x0C\x90\x90\x90\x90\x90\x8D\x86\x2A\x2A\x2A\x2A\x83\xC4\x10\x6A\x00\x6A\x00",
			"-------+++++-------------",
#elif defined KE_ARCH_X64
			// lea rsi, "Scorch"; mov rdi, r12; call UTIL_DecalTrace; mov rdi, rbx; xor edx, edx; pxor xmm0, xmm0 (CS:S build 11345315)
			(unsigned char *)"\x48\x8D\x35\x2A\x2A\x2A\x2A\x4C\x89\xE7\xE8\x2A\x2A\x2A\x2A\x48\x89\xDF\x31\xD2\x66\x0F\xEF\xC0",
			"xxx????xxxx????xxxxxxxxx",
			(unsigned char *)"\x48\x8D\x35\x2A\x2A\x2A\x2A\x4C\x89\xE7\x90\x90\x90\x90\x90\x48\x89\xDF\x31\xD2\x66\x0F\xEF\xC0",
			"----------+++++---------",
#endif
			SERVER_BIN
		},
		// 18: void CPlantedC4::Explode( trace_t *pTrace, int bitsDamageType ) NOP out UTIL_DecalTrace( pTrace, "Scorch" ); same reason as 17.
		{
			"_ZN10CPlantedC47ExplodeEP10CGameTracei",
#if defined KE_ARCH_X86
			// add esp, 0x18; push eax ("Scorch"); push [ebp+0xC]; call UTIL_DecalTrace; add esp, 0xC; push 0; push 0 (CS:S build 11345315)
			(unsigned char *)"\x83\xC4\x18\x50\xFF\x75\x0C\xE8\x2A\x2A\x2A\x2A\x83\xC4\x0C\x6A\x00\x6A\x00",
			"xxxxxxxx????xxxxxxx",
			(unsigned char *)"\x83\xC4\x18\x50\xFF\x75\x0C\x90\x90\x90\x90\x90\x83\xC4\x0C\x6A\x00\x6A\x00",
			"-------+++++-------",
#elif defined KE_ARCH_X64
			// mov rdi, r14; call UTIL_DecalTrace; movss xmm3, [rip+x]; lea rdi, [r14+0xC]; xor edx, edx (CS:S build 11345315)
			(unsigned char *)"\x4C\x89\xF7\xE8\x2A\x2A\x2A\x2A\xF3\x0F\x10\x1D\x2A\x2A\x2A\x2A\x49\x8D\x7E\x2A\x31\xD2",
			"xxxx????xxxx????xxx?xx",
			(unsigned char *)"\x4C\x89\xF7\x90\x90\x90\x90\x90\xF3\x0F\x10\x1D\x2A\x2A\x2A\x2A\x49\x8D\x7E\x2A\x31\xD2",
			"---+++++--------------",
#endif
			SERVER_BIN
		},
		// 19: void CEnvExplosion::InputExplode( inputdata_t &inputdata ) NOP out UTIL_DecalTrace( &tr, "Scorch" ); same reason as 17.
		{
			"_ZN13CEnvExplosion12InputExplodeER11inputdata_t",
#if defined KE_ARCH_X86
			// lea eax, [ebx+"Scorch"]; push eax; push edi; call UTIL_DecalTrace; mov eax, [esi+m_spawnflags]; add esp, 0x10; jmp (CS:S build 11345315)
			(unsigned char *)"\x8D\x83\x2A\x2A\x2A\x2A\x50\x57\xE8\x2A\x2A\x2A\x2A\x8B\x86\x2A\x2A\x2A\x2A\x83\xC4\x10\xE9",
			"xx????xxx????xx????xxxx",
			(unsigned char *)"\x8D\x83\x2A\x2A\x2A\x2A\x50\x57\x90\x90\x90\x90\x90\x8B\x86\x2A\x2A\x2A\x2A\x83\xC4\x10\xE9",
			"--------+++++----------",
#elif defined KE_ARCH_X64
			// mov rdi, rbx; call UTIL_DecalTrace; mov eax, [r13+0x20C] (CS:S build 11345315)
			(unsigned char *)"\x48\x89\xDF\xE8\x2A\x2A\x2A\x2A\x41\x8B\x85\x0C\x02\x00\x00",
			"xxxx????xxxxx??",
			(unsigned char *)"\x48\x89\xDF\x90\x90\x90\x90\x90\x41\x8B\x85\x0C\x02\x00\x00",
			"---+++++-------",
#endif
			SERVER_BIN,
			0x800,
			1
		},
		// 20: CCSBot::FindMostDangerousThreat keeps the visible enemies in a stack array threat[MAX_THREATS] (16), sorted by distance.
		// When it is full and a closer enemy shows up, the insertion shifts threat[15] into threat[16], one past the end.
		// On x86 that slot is another local; on x86_64 it is the caller's saved rbx (the bot's this pointer), so
		// CCSBot::UpdateReactionQueue crashes right after the call once a bot sees 17+ enemies at once.
		// Cap the count at 15 instead of 16 (threatCount += threatCount < 15): every write then stays inside the array.
		{
			"_ZN6CCSBot23FindMostDangerousThreatEv",
#if defined KE_ARCH_X86
			(unsigned char *)"\x83\xFE\x10\x0F\x9C\xC0\x01\xC6",
			"xxxxxxxx",
			(unsigned char *)"\x83\xFE\x0F\x0F\x9C\xC0\x01\xC6",
			"--+-----", // cmp esi, 16 -> cmp esi, 15
#elif defined KE_ARCH_X64
			(unsigned char *)"\x31\xC0\x83\xFE\x10\x0F\x9C\xC0\x01\xC6",
			"xxxxxxxxxx",
			(unsigned char *)"\x31\xC0\x83\xFE\x0F\x0F\x9C\xC0\x01\xC6",
			"----+-----", // cmp esi, 16 -> cmp esi, 15
#endif
			SERVER_BIN,
#if defined KE_ARCH_X86
			0x2400 // the cmp is at +0x1DA6 in a 0x23D1 byte function (CS:S build 11345315)
#elif defined KE_ARCH_X64
			0x2400 // the cmp is at +0x1DE4 in a 0x23C9 byte function (CS:S build 11345315)
#endif
		}
#if defined KE_ARCH_X64
		,
		// 21 + 22: BotCOS / BotSIN read cosTable[(int)(AngleNormalizePositive(angle) * 255 / 360)].
		// A NaN angle (seen as CCSBot::m_forwardAngle in FeelerReflexAdjustment) makes cvttss2si return 0x80000000.
		// On x86 the 32-bit address wraps (0x80000000 * 4 = 0) and reads cosTable[0]; on x86_64 cltq sign-extends it
		// and the load lands 8 GiB below the table: crash at BotSIN+0x27 on Z.REVIVAL (13/11/2026, twice).
		// Convert to a 64-bit register instead (cvttss2si rax; nop replaces cvttss2si eax; cltq): valid angles give the
		// same index, and NaN gives 0x8000000000000000 * 4 = 0 like on x86.
		{
			"_Z6BotCOSf",
			(unsigned char *)"\xF3\x0F\x2C\xC0\x48\x98\xF3\x0F\x10\x04\x82",
			"xxxxxxxxxxx",
			(unsigned char *)"\xF3\x48\x0F\x2C\xC0\x90\xF3\x0F\x10\x04\x82",
			"-+++++-----", // cvttss2si eax, xmm0; cltq -> cvttss2si rax, xmm0; nop
			SERVER_BIN,
			0x40 // the conversion is at +0x21 in a 0x2D byte function (CS:S build 11345315)
		},
		{
			"_Z6BotSINf",
			(unsigned char *)"\xF3\x0F\x2C\xC0\x48\x98\xF3\x0F\x10\x04\x82",
			"xxxxxxxxxxx",
			(unsigned char *)"\xF3\x48\x0F\x2C\xC0\x90\xF3\x0F\x10\x04\x82",
			"-+++++-----", // cvttss2si eax, xmm0; cltq -> cvttss2si rax, xmm0; nop
			SERVER_BIN,
			0x40 // the conversion is at +0x29 in a 0x35 byte function (CS:S build 11345315)
		}
#endif
	};

	if (g_SvForceCTSpawn->GetInt())
	{
		gs_Patches.push_back({
			// 2: only select CT spawnpoints
			"_ZN9CCSPlayer19EntSelectSpawnPointEv",
#if defined KE_ARCH_X86
			// cmp eax, 3 (TEAM_CT); je rel32 <CT spawn path> -> nop; jmp rel32 (same displacement, same end address) (CS:S build 11345315)
			(unsigned char *)"\x83\xF8\x03\x0F\x84\x2A\x2A\x2A\x2A\x83\xEC\x0C\x56\xE8\x2A\x2A\x2A\x2A\x83\xC4\x10\x83\xF8\x02",
			"xxxxx????xxxxx????xxxxxx",
			(unsigned char *)"\x83\xF8\x03\x90\xE9\x2A\x2A\x2A\x2A\x83\xEC\x0C\x56\xE8\x2A\x2A\x2A\x2A\x83\xC4\x10\x83\xF8\x02",
			"---++-------------------",
#elif defined KE_ARCH_X64
			// cmp eax, 3 (TEAM_CT); je rel32 <CT spawn path> -> nop; jmp rel32 (same displacement, same end address) (CS:S build 11345315)
			(unsigned char *)"\x83\xF8\x03\x0F\x84\x2A\x2A\x2A\x2A\x48\x89\xDF\xE8\x2A\x2A\x2A\x2A\x83\xF8\x02",
			"xxxxx????xxxx????xxx",
			(unsigned char *)"\x83\xF8\x03\x90\xE9\x2A\x2A\x2A\x2A\x48\x89\xDF\xE8\x2A\x2A\x2A\x2A\x83\xF8\x02",
			"---++---------------",
#endif
			SERVER_BIN
		});
		gs_Patches.push_back({
			// 3: don't check if we have T spawns
			"_ZN12CCSGameRules18NeededPlayersCheckERb",
#if defined KE_ARCH_X86
			// je +0xA -> jne +0x5B (same target as the second jne: the "teams have players" path), and NOP only the call to Msg:
			// the lea/sub/push/pop around it stay, so the stack stays balanced (CS:S build 11345315)
			(unsigned char *)"\x74\x0A\x8B\x86\x2A\x2A\x2A\x2A\x85\xC0\x75\x51\x8D\x83\x2A\x2A\x2A\x2A\x83\xEC\x0C\x50\xE8\x2A\x2A\x2A\x2A",
			"xxxx????xxxxxx????xxxxx????",
			(unsigned char *)"\x75\x5B\x8B\x86\x2A\x2A\x2A\x2A\x85\xC0\x75\x51\x8D\x83\x2A\x2A\x2A\x2A\x83\xEC\x0C\x50\x90\x90\x90\x90\x90",
			"++--------------------+++++",
#elif defined KE_ARCH_X64
			(unsigned char *)"\x74\x0A\x8B\x8F\xC8\x02\x00\x00\x85\xC9\x75\x4F\x48\x8D\x3D\x90\x75\x1F\x00\x31\xC0\xE8\x11\x02\xB3\xFF",
			"xxxx????xxxxxxx????xxx????",
			(unsigned char *)"\x75\x59\x8B\x8F\xC8\x02\x00\x00\x85\xC9\x75\x4F\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90",
			"++----------++++++++++++++", // NOP the whole lea rdi, [rip+msg] / xor eax / call Msg
#endif
			SERVER_BIN
		});

		if (g_SvLogs->GetInt())
		{
			g_pSM->LogMessage(myself, "Forcing CT spawn");
		}
	}

	if (g_SvSkipCashReset->GetInt())
	{
		gs_Patches.push_back({
			// 9: dont reset cash to 16000 when buying an item
			"_ZN9CCSPlayer10AddAccountEibbPKc",
#if defined KE_ARCH_X86
			(unsigned char *)"\x3D\x80\x3E\x00\x00\x0F\x8F\x00\x00\x00\x00\x8D\x65",
			"x????xx????xx",
			(unsigned char *)"\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x8D\x65",
			"+++++++++++--",
#elif defined KE_ARCH_X64
			// cmp eax, 16000; jg <clamp>; add rsp, 0x10 (CS:S build 11345315)
			(unsigned char *)"\x3D\x80\x3E\x00\x00\x0F\x8F\x2A\x2A\x2A\x2A\x48\x83\xC4\x10",
			"xxxxxxx????xxxx",
			(unsigned char *)"\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x48\x83\xC4\x10",
			"+++++++++++----",
#endif
			SERVER_BIN
		});
	}

	if (g_SvAlwaysTransmitPointViewControl->GetInt())
	{
		gs_Patches.push_back({
			// 12: Always transmit point_viewcontrol (for debugging)
			"_ZN14CTriggerCamera19UpdateTransmitStateEv",
#if defined KE_ARCH_X86
			// cmp dword ptr [eax+m_state], 1; je -> jmp (CS:S build 11345315)
			(unsigned char *)"\x83\xB8\x2A\x2A\x2A\x2A\x01\x74\x2A",
			"xx????xx?",
			(unsigned char *)"\x83\xB8\x2A\x2A\x2A\x2A\x01\xEB\x2A",
			"-------+-",
#elif defined KE_ARCH_X64
			(unsigned char *)"\x83\xBF\x2A\x2A\x2A\x2A\x01\x74\x0F",
			"xx????xxx",
			(unsigned char *)"\x83\xBF\x2A\x2A\x2A\x2A\x01\xEB\x0F",
			"-------+-",
#endif
			SERVER_BIN
		});
	}

	// Apply all patches
	for (size_t i = 0; i < gs_Patches.size(); i++)
	{
		struct SrcdsPatch *pPatch = &gs_Patches[i];

		// PatchLen has to be the number of opcodes for a function call which is just E8 followed by 4 byes
		int PatchLen = !pPatch->functionCall ? strlen(pPatch->pPatchPattern) : strlen(reinterpret_cast<const char*>(pPatch->pPatch));

		if ((int)strlen(pPatch->pPatchApplyMask) != PatchLen)
		{
			g_pSM->LogError(myself, "Patch apply mask length does not match patch pattern length for symbol: %s", pPatch->pSignature);
			bSuccess = false;
			continue;
		}

		bool bValidMask = true;
		for (int j = 0; j < PatchLen; j++)
		{
			if (pPatch->pPatchApplyMask[j] != '+' && pPatch->pPatchApplyMask[j] != '-')
			{
				bValidMask = false;
				break;
			}
		}

		if (!bValidMask)
		{
			g_pSM->LogError(myself, "Patch apply mask contains invalid characters (expected only '+' or '-') for symbol: %s", pPatch->pSignature);
			bSuccess = false;
			continue;
		}

		void *pBinary = dlopen(pPatch->pLibrary, RTLD_NOW);
		if (!pBinary)
		{
			g_pSM->LogError(myself, "Could not dlopen %s", pPatch->pLibrary);
			bSuccess = false;
			continue;
		}

		pPatch->pAddress = (uintptr_t)memutils->ResolveSymbol(pBinary, pPatch->pSignature);
		dlclose(pBinary);
		if (!pPatch->pAddress)
		{
			g_pSM->LogError(myself, "Could not find symbol: %s in %s (%p)",
				pPatch->pSignature, pPatch->pLibrary, pBinary);
			bSuccess = false;
			continue;
		}

		SrcdsPatch::Restore **ppRestore = &pPatch->pRestore;

		uintptr_t functionAddress = 0x00; // For patches that NOP function calls.

		// If it's a function call patch, resolve the target function address ONCE before applying patches
		if (pPatch->functionCall)
		{
			uintptr_t startAddr = FindPattern(pPatch->pAddress, pPatch->pPatchSignature, pPatch->pPatchPattern, pPatch->range);
			if (startAddr)
			{
				functionAddress = FindFunctionAddressByPattern(startAddr, strlen(pPatch->pPatchPattern));
				if (functionAddress && g_SvLogs->GetInt())
					g_pSM->LogMessage(myself, "Found patched function address for symbol: %s (%p)", pPatch->pSignature, functionAddress);
			}
		}

		uintptr_t ofs = 0;
		int found;
		for (found = 0; found < pPatch->occurrences; found++)
		{
			if (ofs >= (uintptr_t)pPatch->range)
				break;

			uintptr_t pPatchAddress = 0x00;
			if (pPatch->functionCall)
			{
				if (functionAddress)
				{
					pPatchAddress = FindFunctionCall(pPatch->pAddress + ofs, functionAddress, pPatch->range - ofs);
					if (pPatchAddress && g_SvLogs->GetInt())
						g_pSM->LogMessage(myself, "Found occurence (%d) function call for symbol: %s (%p)", found, pPatch->pSignature, pPatchAddress);
				}
			}
			else
				pPatchAddress = FindPattern(pPatch->pAddress + ofs, pPatch->pPatchSignature, pPatch->pPatchPattern, pPatch->range - ofs);

			if (!pPatchAddress)
			{
				if (found)
					break;

				g_pSM->LogError(myself, "Could not find patch signature for symbol: %s", pPatch->pSignature);
				bSuccess = false;
				break;
			}
			ofs = pPatchAddress - pPatch->pAddress + PatchLen;

			// Create restore object
			*ppRestore = (SrcdsPatch::Restore *)new SrcdsPatch::Restore();
			SrcdsPatch::Restore *pRestore = *ppRestore;
			pRestore->pPatchAddress = pPatchAddress;
			pRestore->pOriginal = (unsigned char *)malloc(PatchLen * sizeof(unsigned char));

			SourceHook::SetMemAccess((void *)pPatchAddress, PatchLen, SH_MEM_READ|SH_MEM_WRITE|SH_MEM_EXEC);
			for (int j = 0; j < PatchLen; j++)
			{
				if (pPatch->pPatchApplyMask[j] == '+')
				{
					pRestore->pOriginal[j] = *(unsigned char *)(pPatchAddress + j);
					*(unsigned char *)(pPatchAddress + j) = pPatch->pPatch[j];
				}
			}
			SourceHook::SetMemAccess((void *)pPatchAddress, PatchLen, SH_MEM_READ|SH_MEM_EXEC);

			ppRestore = &((*ppRestore)->pNext);
		}
	}

	if (!bSuccess)
	{
		SDK_OnUnload();
		return false;
	}

	return true;
}

const sp_nativeinfo_t MyNatives[] =
{
	{ "PhysboxToClientMap", PhysboxToClientMap },
	{ NULL, NULL }
};

void CSSFixes::SDK_OnAllLoaded()
{
	sharesys->AddNatives(myself, MyNatives);
	sharesys->RegisterLibrary(myself, "CSSFixes");
}

bool CSSFixes::RegisterConCommandBase(ConCommandBase *pVar)
{
	/* Always call META_REGCVAR instead of going through the engine. */
	return META_REGCVAR(pVar);
}

void CSSFixes::SDK_OnUnload()
{
	if (g_pDetour_InputTestActivator != NULL)
	{
		g_pDetour_InputTestActivator->Destroy();
		g_pDetour_InputTestActivator = NULL;
	}

	if (g_pDetour_PostConstructor != NULL)
	{
		g_pDetour_PostConstructor->Destroy();
		g_pDetour_PostConstructor = NULL;
	}

	if (g_pDetour_CreateEntityByName != NULL)
	{
		g_pDetour_CreateEntityByName->Destroy();
		g_pDetour_CreateEntityByName = NULL;
	}

	if (g_pDetour_PassesFilterImpl != NULL)
	{
		g_pDetour_PassesFilterImpl->Destroy();
		g_pDetour_PassesFilterImpl = NULL;
	}

	if (g_pDetour_FindUseEntity != NULL)
	{
		g_pDetour_FindUseEntity->Destroy();
		g_pDetour_FindUseEntity = NULL;
	}

	if (g_pDetour_CTraceFilterSimple != NULL)
	{
		g_pDetour_CTraceFilterSimple->Destroy();
		g_pDetour_CTraceFilterSimple = NULL;
	}

	if (g_pDetour_KeyValue != NULL)
	{
		g_pDetour_KeyValue->Destroy();
		g_pDetour_KeyValue = NULL;
	}

	if (g_pDetour_FireBullets != NULL)
	{
		g_pDetour_FireBullets->Destroy();
		g_pDetour_FireBullets = NULL;
	}

	if (g_pDetour_SwingOrStab != NULL)
	{
		g_pDetour_SwingOrStab->Destroy();
		g_pDetour_SwingOrStab = NULL;
	}

	if (g_pDetour_VariantSet != NULL)
	{
		g_pDetour_VariantSet->Destroy();
		g_pDetour_VariantSet = NULL;
	}

	if (g_pDetour_AnalyzeCameras != NULL)
	{
		g_pDetour_AnalyzeCameras->Destroy();
		g_pDetour_AnalyzeCameras = NULL;
	}

	if (g_pDetour_StartFixedCameraShot != NULL)
	{
		g_pDetour_StartFixedCameraShot->Destroy();
		g_pDetour_StartFixedCameraShot = NULL;
	}

	if (g_pDetour_ScriptTraceLineEx != NULL)
	{
		g_pDetour_ScriptTraceLineEx->Destroy();
		g_pDetour_ScriptTraceLineEx = NULL;
	}

	if (g_pDetour_ScriptTraceHull != NULL)
	{
		g_pDetour_ScriptTraceHull->Destroy();
		g_pDetour_ScriptTraceHull = NULL;
	}

	if (g_pDetour_ScriptGetValue != NULL)
	{
		g_pDetour_ScriptGetValue->Destroy();
		g_pDetour_ScriptGetValue = NULL;
	}

	if (g_SH_SkipTwoEntitiesShouldHitEntity)
		SH_REMOVE_HOOK_ID(g_SH_SkipTwoEntitiesShouldHitEntity);

	if (g_SH_SimpleShouldHitEntity)
		SH_REMOVE_HOOK_ID(g_SH_SimpleShouldHitEntity);

	gameconfs->CloseGameConfigFile(g_pGameConf);

	// Revert all applied patches
	for (size_t i = 0; i < gs_Patches.size(); i++)
	{
		struct SrcdsPatch *pPatch = &gs_Patches[i];
		int PatchLen = !pPatch->functionCall ? strlen(pPatch->pPatchPattern) : strlen(reinterpret_cast<const char*>(pPatch->pPatch));

		SrcdsPatch::Restore *pRestore = pPatch->pRestore;
		while (pRestore)
		{
			if (!pRestore->pOriginal)
				break;

			SourceHook::SetMemAccess((void *)pRestore->pPatchAddress, PatchLen, SH_MEM_READ|SH_MEM_WRITE|SH_MEM_EXEC);
			for (int j = 0; j < PatchLen; j++)
			{
				if (pPatch->pPatchApplyMask[j] == '+')
				{
					*(unsigned char *)(pRestore->pPatchAddress + j) = pRestore->pOriginal[j];
				}
			}
			SourceHook::SetMemAccess((void *)pRestore->pPatchAddress, PatchLen, SH_MEM_READ|SH_MEM_EXEC);

			free(pRestore->pOriginal);
			pRestore->pOriginal = NULL;

			void *freeMe = pRestore;
			pRestore = pRestore->pNext;
			free(freeMe);
		}
	}
}

bool CSSFixes::SDK_OnMetamodLoad(ISmmAPI *ismm, char *error, size_t maxlen, bool late)
{
	GET_V_IFACE_CURRENT(GetEngineFactory, g_pCVar, ICvar, CVAR_INTERFACE_VERSION);
	ConVar_Register(0, this);
	return true;
}

uintptr_t FindPattern(uintptr_t BaseAddr, const unsigned char *pData, const char *pPattern, size_t MaxSize)
{
	unsigned char *pMemory;
	uintptr_t PatternLen = strlen(pPattern);

	pMemory = reinterpret_cast<unsigned char *>(BaseAddr);

	for (uintptr_t i = 0; i < MaxSize; i++)
	{
		uintptr_t Matches = 0;
		while(*(pMemory + i + Matches) == pData[Matches] || pPattern[Matches] != 'x')
		{
			Matches++;
			if (Matches == PatternLen)
				return (uintptr_t)(pMemory + i);
		}
	}

	return 0x00;
}

uintptr_t FindFunctionCall(uintptr_t BaseAddr, uintptr_t Function, size_t MaxSize)
{
	unsigned char *pMemory;
	pMemory = reinterpret_cast<unsigned char *>(BaseAddr);

	for (uintptr_t i = 0; i < MaxSize; i++)
	{
		if (pMemory[i] == 0xE8) // CALL
		{
#if defined KE_ARCH_X86
			uintptr_t CallAddr = *reinterpret_cast<uint32_t *>(pMemory + i + 1);
			CallAddr += reinterpret_cast<uintptr_t>(pMemory + i + 5);
#elif defined KE_ARCH_X64
			int32_t offset = *reinterpret_cast<int32_t *>(pMemory + i + 1);
			uintptr_t CallAddr = reinterpret_cast<uintptr_t>(pMemory + i + 5) + offset;
#else
			#error "unsupported architecture"
#endif
			if (CallAddr == Function)
				return (uintptr_t)(pMemory + i);
		}
	}

	return 0x00;
}

uintptr_t FindFunctionAddressByPattern(uintptr_t StartAddr, size_t MaxSize)
{
	// Find the E8 opcode so we can calculate the desired function's address.
	// The E8 opcode and what follows it (The 4 bytes) have to be at the end of the pattern.
	uintptr_t E8Addr = StartAddr + (MaxSize - 5);

	// Just a safety chekc
	if (*reinterpret_cast<unsigned char *>(E8Addr) != 0xE8)
		return 0x00;

	// rel32 is signed: calls into the PLT go backwards. Keep the sign on x86_64.
	int32_t offset = *reinterpret_cast<int32_t *>(E8Addr + 1);
	return E8Addr + 5 + static_cast<intptr_t>(offset);
}
