# Counter-Strike: Source bug fixes
### Fixes crash in filter_activator_*->TestActivator() when activator isn't valid anymore.
### Fixes game_ui lag and player_speedmod turning off your flashlight.

# Patchnotes
### Thanks to the leaked Source Engine 2007 sourcecode.

#### File: se2007/game/server/game_ui.cpp
##### Line 292:

```C
void CGameUI::Think( void )
[...]
	pPlayer->AddFlag( FL_ONTRAIN );
[...]
```
Replaced **pPlayer->AddFlag( FL_ONTRAIN );** with **NOP** to fix prediction issues
while having game_ui active.

#### File: se2007/game/server/player.cpp
##### Line: 7587

```C
void CMovementSpeedMod::InputSpeedMod(inputdata_t &data)
[...]
			// Turn off the flashlight
			if ( pPlayer->FlashlightIsOn() )
			{
				pPlayer->FlashlightTurnOff();
			}
[...]
```

**NOP**'d out the block.

#### File: game/server/cstrike/bot/cs_bot_vision.cpp

```C
CCSPlayer *CCSBot::FindMostDangerousThreat( void )
[...]
	enum { MAX_THREATS = 16 };
[...]
					for( int k=threatCount-1; k>=j; --k )
						threat[k+1] = threat[k];
[...]
					if (threatCount < MAX_THREATS)
						++threatCount;
[...]
```
With 16 threats stored, inserting a closer one writes **threat[16]**, one past the end of the stack array.
On x86_64 that overwrites the caller's saved `rbx`, and `CCSBot::UpdateReactionQueue` crashes once a bot sees 17 or more enemies.
The count is capped at **15** instead, so every write stays inside the array.

#### File: game/shared/cstrike/bot/bot_util.cpp (x86_64 only)

```C
float BotSIN( float angle )
{
	angle = AngleNormalizePositive( angle - 90 );
	int i = (int)( angle * (COS_TABLE_SIZE-1) / 360.0f );
	return cosTable[i];
}
```
A NaN angle turns `i` into `0x80000000`. On x86 the 32-bit address wraps and `cosTable[0]` is read; on x86_64 the index is sign-extended,
the read lands 8 GiB before the table and `CCSBot::FeelerReflexAdjustment` crashes in `BotSIN`.
`BotSIN` and `BotCOS` convert the angle to a 64-bit register instead, so a NaN reads `cosTable[0]` like on x86 and valid angles are unchanged.

#### File: game/server/variant_t.cpp

```C
void variant_t::Set( fieldtype_t ftype, void *data )
{
	fieldType = ftype;

	switch ( ftype )
	{
[...]
	default:
		bVal = false;
		fieldType = FIELD_VOID;
		break;
	}
}
```
There is no **FIELD_INPUT** case, so the **OnDefault** output of `logic_case` always fires with an empty value: without a parameter
override, a `math_counter` `SetValue` fails with `!! ERROR: bad input/output link` and a string input gets an empty string.
With **FIELD_INPUT**, the variant is now copied as-is, like in [ValveSoftware/source-sdk-2013#2236](https://github.com/ValveSoftware/source-sdk-2013/pull/2236).

#### File: game/server/hltvdirector.cpp

```C
void CHLTVDirector::AnalyzeCameras()
[...]
		CBaseEntity *pCamera = m_pFixedCameras[ iCameraIndex ];
[...]
		Vector vCamPos = pCamera->GetAbsOrigin();
[...]
```
**m_pFixedCameras** holds raw pointers and is only filled on level init. When a map removes a `point_viewcontrol` during play,
SourceTV keeps using the freed entity and the server can hang in `CBaseEntity::CalcAbsolutePosition` until the watchdog kills it.
Removed cameras are now dropped from the list before `AnalyzeCameras` and `StartFixedCameraShot` use it, and a shot queued for a
camera index that no longer exists is skipped.

#### File: game/server/vscript_server.cpp

```C
static bool Script_TraceLineEx( HSCRIPT hTable )
[...]
	ScriptVariant_t rval;
[...]
	if (g_pScriptVM->GetValue( hTable, "start", &rval ) )
		vStart = rval;
[...]
```
**CSquirrelVM::GetValue** takes a reference on the Squirrel object, then returns a copy of the Vector. `TraceLineEx` and `TraceHull` never release
the copy, and **ReleaseValue** could not drop the reference: the copy doesn't know which object it came from. Every new Vector given to a trace
stays in the VM's reference table until the map change, and that table is rebuilt in one go each time it doubles: longer and longer lag spikes.
While one of these two functions runs, both the reference and the copy are now released. Scripts and trace results are unchanged.

# Configuration
In cstrike/cfg/server.cfg add this
```
//============================================================================
// Late load support - since multiples things need to be init before load it
// The upcoming extensions can not use autoload file

sm exts load CSSFixes
```
