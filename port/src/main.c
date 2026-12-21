#include <stdlib.h>
#include <stdio.h>
#include <PR/ultratypes.h>
#include <PR/ultrasched.h>
#include <PR/os_message.h>

#include "lib/main.h"
#include "game/modoptions.h"
#include "game/modrandom.h"
#include "game/modrun.h"
#include "game/modghost.h"
#include "ghostnet.h"
#include "handtint.h"
#include "crashreport.h"
#include "update.h"
#include "patchnotes.h"
#include "community.h"
#include "game/modspectate.h"
#include "game/stagetable.h"
#include "game/mplayer/mplayer.h"
#include "bss.h"
#include "data.h"

#include "video.h"
#include "../fast3d/gfx_api.h"
#include "audio.h"
#include "input.h"
#include "fs.h"
#include <string.h>
#include <strings.h>
#include "modloader.h"
#include "modborrow.h"
#include "romdata.h"
#include "record.h"
#include "texpack.h"
#include "screenshot.h"
#include "trace.h"
#include "xblamesh.h"
#include "roomsheen.h"
#include "xblastage.h"
#include "xblatex.h"
#include "config.h"
#include "langpack.h"
#include "mod.h"
#include "gexplusrom.h"
#include "system.h"
#include "statehash.h"
#include "net/net.h"
#include "utils.h"
#include "gebean.h"
#include "modenhance.h"

u32 g_OsMemSize = 0;
// Upstream's 16 is the N64's 8MB with room to spare. This fork spends memory the
// N64 never had: eighty simulants rather than eight - each one a head modeldef of
// its own, some fifty kilobytes, because a head is offset to fit its body - and
// bodies that stay where they fell. 64MB is nothing on a PC and is what those
// cost with room over; pd.ini wins over this, so a file written by an older build
// still says 16 and will want raising by hand.
s32 g_OsMemSizeMb = 64;
u8 g_Is4Mb = 0;
s8 g_Resetting = false;
OSSched g_Sched;

OSMesgQueue g_MainMesgQueue;
OSMesg g_MainMesgBuf[32];

u8 *g_MempHeap = NULL;
u32 g_MempHeapSize = 0;

u32 g_VmNumTlbMisses = 0;
u32 g_VmNumPageMisses = 0;
u32 g_VmNumPageReplaces = 0;
u8 g_VmShowStats = 0;

s32 g_TickRateDiv = 1;
s32 g_FixedStep = 0; // --fixed-step (60) or --fixed-fps N, see frametimeCalculate()
s32 g_ExitFrame = 0; // --exit-frame N: quit when the level reaches frame N, so a measured run covers the same frames whatever its speed (lvTick)
s32 g_SkipCutscenes = 0; // --skip-cutscenes: every cutscene skipped as soon as it lets itself be, so a headless mission run reaches play (playerTickCutscene)
s32 g_AlarmAtFrame = 0; // --alarm-at N: raise the alarm at that level frame, so a headless run exercises what the alarm sets off (lvTick)
s32 g_ShotFrame = 0; // --screenshot-frame N: take one at that level frame, so two runs can be compared at the same moment (lvTick)
s32 g_TickExtraSleep = true;

s32 g_SkipIntro = false;

s32 g_FileAutoSelect = -1;

extern s32 g_StageNum;

s32 bootGetMemSize(void)
{
	return (s32)g_OsMemSize;
}

void *bootAllocateStack(s32 threadid, s32 size)
{
	static u8 bruh[0x1000];
	return bruh;
}

void bootCreateSched(void)
{
	osCreateMesgQueue(&g_MainMesgQueue, g_MainMesgBuf, ARRAYCOUNT(g_MainMesgBuf));
	if (osTvType == OS_TV_MPAL) {
		osCreateScheduler(&g_Sched, NULL, OS_VI_MPAL_LAN1, 1);
	} else {
		osCreateScheduler(&g_Sched, NULL, OS_VI_NTSC_LAN1, 1);
	}
}

static void gameInit(void)
{
	osMemSize = g_OsMemSizeMb * 1024 * 1024;

	for (s32 i = 0; i < MAX_LOCAL_PLAYERS; ++i) {
		struct extplayerconfig *cfg = g_PlayerExtCfg + i;
		cfg->fovzoommult = cfg->fovzoom ? cfg->fovy / 60.0f : 1.0f;
	}

	if (g_HudCenter == HUDCENTER_NORMAL) {
		g_HudAlignModeL = G_ASPECT_CENTER_EXT;
		g_HudAlignModeR = G_ASPECT_CENTER_EXT;
	} else if (g_HudCenter == HUDCENTER_WIDE) {
		g_HudAlignModeL = G_ASPECT_LEFT_EXT | G_ASPECT_WIDE_EXT;
		g_HudAlignModeR = G_ASPECT_RIGHT_EXT | G_ASPECT_WIDE_EXT;
	}
}

static void cleanup(void)
{
	// netplay: a goodbye to whoever is connected
	if (g_NetMode != NETMODE_NONE || g_NetLobbyActive) netShutdown();
	sysLogPrintf(LOG_NOTE, "shutdown");
	// Before anything else: an unfinished mp4 has no index and will not play.
	recordStop();
	// Before videoShutdown(): the decode worker hands its images to the
	// renderer, so it has to be the one that stops first.
	texpackAsyncShutdown();
	// F7 dumps still queued for the writer thread.
	texpackDumpFlush();
	// a dedicated server has no player of its own to save settings for
	if (!g_NetDedicated) {
		inputSaveBinds();
		configSave(CONFIG_PATH);
	}
	videoShutdown();
	// After it, for the same reason as the pack worker: the renderer is what
	// asks for an XBLA mesh's texture, so nothing may close the package it
	// comes out of while there is still a frame in flight.
	xblaTexShutdown();
	crashShutdown();
	// TODO: actually shut down all subsystems

	// Stops a download in flight and waits for the update worker, which
	// matters: a download given up on leaves a file the next start deletes,
	// but quitting between the two renames that swap the binary would leave
	// the game somewhere it cannot be started from.
	updateShutdown();

	// And a community pack download, which is the same bargain: giving up on
	// one leaves a file under a dotted name that the next install overwrites.
	communityShutdown();

	// Last, and only if Check for Updates put a new build in place. It goes
	// here rather than after mainProc() because what starts must not be
	// sharing a window, an audio device or a config file with what it
	// replaces, and this is the point where none of those are open any more.
	// On everything but Windows it never returns.
	updateRelaunchIfStaged();

	// Same thing for a restart the player asked for, and last for the same
	// reason: the config that names the mod to mount has just been written.
	if (sysRestartRequested()) {
		updateRelaunchSelf();
	}
}

/**
 * Mod.SettingsRevision: which of the default changes below a pd.ini has been
 * through. A default only reaches a fresh pd.ini - the game writes every key on
 * exit, so a tester who ran an older build has the old value on disk - and
 * these were changed for exactly those testers. Each revision is applied once
 * and the number is written back, so a setting the player changes afterwards
 * is theirs. A fresh pd.ini goes through it too, which only sets the defaults
 * it already has.
 *
 * 1 (2026-09-14, at the user's request): Level Reflections follow movement,
 * Reflection Style is Level Metal, the title logo is Statue & Metal.
 * 2 (2026-10-12, the owner): Net.LagCompMaxMs 200 -> 300 where it was still
 * the old default (F3 20261012-123437: a 220 ms link had every shot capped).
 * 3 (2026-10-14): Net.LagCompWalk off, which notes 65 had written on (players
 * walked into each other and stuck there, F3 20261014-044547).
 */
#define SETTINGS_REVISION 3

static s32 g_SettingsRevision = 0;

static void mainApplySettingsRevision(void)
{
	if (g_SettingsRevision < 1) {
		roomSheenSetStockFollow(1);
		xblaMeshSetReflectStyle(XBLAMESH_REFLECT_METAL);
		xblaMeshSetLogoMaterial(1);
	}

	if (g_SettingsRevision < 2) {
		netLagCompRaiseOldDefault();
	}

	if (g_SettingsRevision < 3) {
		netLagCompWalkOffOnce();
	}

	g_SettingsRevision = SETTINGS_REVISION;
}

/**
 * The servers moved from texturepacks.art to dabdavis.com (2026-12-21). The
 * game writes every key on exit, so every pd.ini from before names the old
 * host and a new default never reaches it. By value and at every start rather
 * than by Mod.SettingsRevision: the old name is given up, so nothing may go on
 * sending account PINs to it, an old pd.ini copied in later included. Any
 * other server a player set is left alone.
 */
static void mainMoveOldServer(const char *key)
{
	static const char *const old[] = {
		"https://texturepacks.art", "https://www.texturepacks.art",
		"http://texturepacks.art", "http://www.texturepacks.art",
	};
	char path[256];
	s32 type;
	void *ptr;
	u32 max;

	if (!configGetEntry(key, &type, &ptr, &max) || type != CONFIG_TYPE_STR || !max) {
		return;
	}

	for (u32 i = 0; i < ARRAYCOUNT(old); i++) {
		const size_t len = strlen(old[i]);
		const char *url = ptr;

		// the whole host: not texturepacks.art.example.com
		if (strncmp(url, old[i], len) == 0 && (url[len] == '/' || url[len] == '\0')) {
			snprintf(path, sizeof(path), "%s", url + len);
			snprintf(ptr, max, "https://dabdavis.com%s", path);
			sysLogPrintf(LOG_NOTE, "%s: texturepacks.art has moved, now %s", key, (const char *)ptr);
			return;
		}
	}
}

int main(int argc, const char **argv)
{
	sysInitArgs(argc, argv);

	if (!sysArgCheck("--no-crash-handler")) {
		crashInit();
	}

	sysInit();
	fsInit();
	configInit();
	mainMoveOldServer("Mod.GhostServer");
	mainMoveOldServer("Net.LobbyServer");
	// the language, before anything is drawn (langpack.h)
	langpackInit();
	// Straight after the config and before anything can write it: whether
	// pd.ini was there when the game started is half of what decides it.
	patchnotesInit();
	updatenoticeInit();

	// A pd.ini keeps the MemorySize it was written with, and 16 was the default
	// here before v1.0 and still is upstream. That heap cannot hold the XBLA
	// stages, a texture pack's levels or a mod's maps: the stage pool runs dry
	// and whichever caller did not check for NULL crashes, which is what
	// several v3.5.0 crash reports were. 4 is the N64's 4MB mode (g_Is4Mb) and
	// is left alone as a deliberate choice.
	if (g_OsMemSizeMb > 4 && g_OsMemSizeMb < 64) {
		sysLogPrintf(LOG_WARNING, "Game.MemorySize=%d is too small for this build; raised to 64", g_OsMemSizeMb);
		g_OsMemSizeMb = 64;
	}

	mainApplySettingsRevision();

	// --dedicated (no window, sound or input) and --net-clock-test
	netInitArgs();

	// The window before the mods: GE Plus's arenas are converted from the
	// player's GoldenEye ROM here when they are not there yet, which draws a
	// notice while it works, and they must exist before the mods are mounted.
	videoInit();
	gexPlusRomConvert();
	// and GoldenEye XBLA's characters, levels and props out of the player's
	// archive, the first time, with a notice of its own
	gebeanUnpackAtStartup();
	// and the Community Edition's art over it, where the player has its
	// updater and has not turned it off (gebeance.c) - before the release's
	// models are loaded, so the first start with the zip draws it at once
	gebeanCePrepareAtStartup();

	// After the config, because that is where the chosen mod is written, and
	// before romdataInit(), which is what goes looking for the files it holds.
	modListApplySelection();
	inputInit();

	// Akimbo Triggers rewrites controller binds when it is switched; applying
	// it again here mends a config written by a build that bound it differently
	if (g_ModOptions.akimbotriggers) {
		inputApplyAkimboTriggers(1);
	}
	videoSetCleanTextOutlines(g_ModOptions.cleantext);
	videoSetTextureEnhance(modGetTextureEnhanceScale(), modGetSmoothTextScale());
	videoSetVividColours(modGetVividSaturation(), modGetVividContrast());
	videoSetBlackLevel(modGetBlackLevelLift());
	screenshotInit();
	traceInit();
	recordInit();
	ghostnetInit();
	updateInit();
	// The update notice's check, on the updater's worker: nothing waits for it.
	updatenoticeStart();
	// A report from a run that did not come back, so the menu can offer it.
	crashReportScan();
	if (!g_NetDedicated) {
		audioInit();
	}
	romdataInit();
	modloaderInit();

	g_ValidGbcRomFound = romdataCheckGbcRom();

	gameInit();

	if (fsGetModDir()) {
		modConfigLoad(MOD_CONFIG_FNAME);
	}

	// after the mod's own tables, which the arenas go on top of
	modBorrowArenas();

	// After the mod's lists are in, since a mod's lists keep GoldenEye's out
	gebeanPoolRefresh();

	// netplay: --host/--connect open their socket once the mods are mounted
	if (g_NetMode != NETMODE_NONE) netSessionInit();

	atexit(cleanup);

	bootCreateSched();

	g_OsMemSize = osGetMemSize();

	g_MempHeapSize = g_OsMemSize;
	g_MempHeap = sysMemZeroAlloc(g_MempHeapSize);
	if (!g_MempHeap) {
		sysFatalError("Could not alloc %u bytes for memp heap.", g_MempHeapSize);
	}

	sysLogPrintf(LOG_NOTE, "memp heap at %p - %p", g_MempHeap, g_MempHeap + g_MempHeapSize);
	sysLogPrintf(LOG_NOTE, "rom  file at %p - %p", g_RomFile, g_RomFile + g_RomFileSize);

	g_SndDisabled = sysArgCheck("--no-sound") || g_NetDedicated;

	// Renderer cost, printed every N frames. --gfxbatch caps how many triangles
	// may share a draw call, which is what tells a frame that is bound by
	// issuing draw calls apart from one bound by transforming vertices.
	g_GfxLogStats = sysArgGetInt("--gfxstats", 0);
	g_GfxMaxBufferedTris = sysArgGetInt("--gfxbatch", g_GfxMaxBufferedTris);
	// The texture cache sizes itself; --gfxtexcache N fixes it at N instead,
	// for measuring (gfx_pc.cpp, g_GfxTexCacheSize).
	if (sysArgCheck("--gfxtexcache")) {
		const s32 n = sysArgGetInt("--gfxtexcache", (s32)g_GfxTexCacheSize);
		g_GfxTexCacheSize = n < 8 ? 8 : (u32)n;
		g_GfxTexCacheFixed = 1;
	}

	// Spectator from the first frame. A button press cannot happen before the
	// stage loads, and the headless runs that want this cannot press one at all.
	//
	// This is not the Start Spectating setting: that one is saved on exit, and a
	// flag passed once should not tick a box in Dab's Mod Options for good.
	g_ModSpectateStartArg = sysArgCheck("--spectate");
	g_MpEndlessMatch = sysArgCheck("--endless");

	// --random-run: start a Randomizer run from the first level loaded. The
	// mode is a main menu door, and a headless run cannot press one.
	g_ModRunAutoStart = sysArgCheck("--random-run");

	// --random-mission: deal the booted mission again, the way the page's
	// Random Mission item arms one. A flag rather than a pd.ini key for the
	// reason --spectate is: the roll armed for one headless run should not
	// deal every mission the savedir is used for afterwards.
	if (sysArgCheck("--random-mission")) {
		modRandomArmMission();
	}
	g_ModRunAutoHop = sysArgGetInt("--run-autohop", 0);
	// --run-stage N: the run's first room is on this stage rather than the
	// seed's, so one map's landing can be tested without finding a seed
	g_ModRunFirstStage = sysArgGetInt("--run-stage", -1);
	// --run-room N: and the first landing is in this room when it has a
	// waypoint there - one room's landing without finding a seed for it
	g_ModRunFirstRoom = sysArgGetInt("--run-room", -1);
	// --fixed-step: every frame 1/60 s of game time; --fixed-fps N: 1/N s
	// (30 to 240), the uncapped tick rate's frames made repeatable
	g_FixedStep = sysArgCheck("--fixed-step") ? 60 : 0;
	if (sysArgGetInt("--fixed-fps", 0) > 0) {
		const s32 fps = sysArgGetInt("--fixed-fps", 0);
		g_FixedStep = fps < 30 ? 30 : fps > 240 ? 240 : fps;
	}
	g_ExitFrame = sysArgGetInt("--exit-frame", 0);
	g_StateHashEvery = sysArgGetInt("--state-hash", 0);
	g_ShotFrame = sysArgGetInt("--screenshot-frame", 0);
	g_AlarmAtFrame = sysArgGetInt("--alarm-at", 0);
	g_SkipCutscenes = sysArgCheck("--skip-cutscenes");
	xblaMeshSetVerbose(sysArgCheck("--xbla-mesh-verbose"));
	xblaStageSetVerbose(sysArgCheck("--xbla-stage-verbose"));

	g_StageNum = sysArgGetInt("--boot-stage", STAGE_TITLE);

	// --boot-map NAME / --boot-ge-mission N: a mod's map or one of GE Plus's
	// converted missions, found by name or GoldenEye's mission number, since
	// the ids the mod loader hands out depend on which mods are installed
	// (tools/ci/replaytest.sh's GE Plus cases)
	{
		const char *mapname = sysArgGetString("--boot-map");
		const s32 gemission = sysArgGetInt("--boot-ge-mission", -1);

		if (mapname) {
			s32 found = 0;

			for (s32 i = 1; i <= STAGE_MAX_ID && !found; i++) {
				const char *name = modloaderGetStageMapName(i);

				if (name && strcmp(name, mapname) == 0 && !modloaderStageIsMission(i)) {
					found = i;
				}
			}

			if (found) {
				g_StageNum = found;
			} else {
				sysLogPrintf(LOG_WARNING, "boot map %s: no such map; the maps are:", mapname);

				for (s32 i = 1; i <= STAGE_MAX_ID; i++) {
					const char *name = modloaderGetStageMapName(i);

					if (name) {
						sysLogPrintf(LOG_WARNING, "  0x%02x %s%s", i, name, modloaderStageIsMission(i) ? " (mission)" : "");
					}
				}
			}
		} else if (gemission >= 0) {
			// --boot-ge-variant NAME: the mission is the ROM hack's (Goldfinger
			// 64's), in its mode, as its Perfect Menu row would have chosen it
			const char *variant = sysArgGetString("--boot-ge-variant");

			for (s32 i = 0; variant && gexPlusRomGetVariant(i); i++) {
				if (strcasecmp(gexPlusRomGetVariant(i), variant) == 0) {
					g_GexPlusVariant = gexPlusRomGetVariant(i);
				}
			}

			if (variant && !g_GexPlusVariant) {
				sysLogPrintf(LOG_WARNING, "boot GE variant %s: not converted", variant);
			}

			const s32 stage = modloaderMissionStage(gemission);

			if (stage) {
				g_StageNum = stage;
			} else {
				sysLogPrintf(LOG_WARNING, "boot GE mission %d: not registered (is the GoldenEye ROM converted?)", gemission);
			}
		}
	}

	if (g_StageNum == STAGE_TITLE && (sysArgCheck("--skip-intro") || g_SkipIntro)) {
		// shorthand for --boot-stage 0x26
		g_StageNum = STAGE_CITRAINING;
	} else if (g_StageNum < 0x01 || g_StageNum > STAGE_MAX_ID) {
		// stage num out of range
		g_StageNum = STAGE_TITLE;
	} else if (STAGE_IS_LEVEL(g_StageNum) && stageGetIndex(g_StageNum) < 0) {
		// In range and no stage of that number. Every level id has to be in
		// the stage table, and one that is not reaches lvReset(), where
		// stageGetCurrent() comes back NULL and the first thing to read a
		// field off it crashes - bgunCalculateGunMemCapacity(), for its
		// extragunmem. The number people reach for is usually a row of the
		// table rather than an id: 0x13 is its Air Base row, and Air Base is
		// STAGE_AIRBASE, 0x27.
		//
		// The mod loader's stages count as stages here: modloaderInit() has
		// registered them by now, above.
		sysLogPrintf(LOG_WARNING, "boot stage 0x%02x is not a stage; starting at the title screen",
				g_StageNum);
		g_StageNum = STAGE_TITLE;
	}

	if (g_StageNum != STAGE_TITLE) {
		sysLogPrintf(LOG_NOTE, "boot stage set to 0x%02x", g_StageNum);
	}

	g_FileAutoSelect = sysArgGetInt("--profile", -1);
	if (g_FileAutoSelect >= 0) {
		sysLogPrintf(LOG_NOTE, "player profile set to %d", g_FileAutoSelect);
	}

	mainProc();

	return 0;
}

PD_CONSTRUCTOR static void gameConfigInit(void)
{
	configRegisterInt("Game.MemorySize", &g_OsMemSizeMb, 4, 2048);
	configRegisterInt("Game.CenterHUD", &g_HudCenter, 0, 2);
	configRegisterInt("Game.MenuMouseControl", &g_MenuMouseControl, 0, 1);
	configRegisterFloat("Game.ScreenShakeIntensity", &g_ViShakeIntensityMult, 0.f, 10.f);
	configRegisterInt("Game.TickRateDivisor", &g_TickRateDiv, 0, 10);
	configRegisterInt("Game.ExtraSleep", &g_TickExtraSleep, 0, 1);
	configRegisterInt("Game.SkipIntro", &g_SkipIntro, 0, 1);
	configRegisterInt("Game.DisableMpDeathMusic", &g_MusicDisableMpDeath, 0, 1);
	configRegisterInt("Game.GEMuzzleFlashes", &g_BgunGeMuzzleFlashes, 0, 1);
	configRegisterInt("Game.MaxExplosions", &g_MaxExplosionsSetting, 6, 96);

	// Dab's Mod Options: what this fork added, and how to turn it off. See
	// src/include/game/modoptions.h.
	configRegisterInt("Mod.JumpHeight", &g_ModOptions.jumpheight, 0, JUMPHEIGHT_MAX);
	configRegisterInt("Mod.JumpFor", &g_ModOptions.jumpwho, MODWHO_EVERYONE, MODWHO_PLAYERSONLY);
	configRegisterInt("Mod.CombatRoll", &g_ModOptions.roll, MODROLL_OFF, MODROLL_PLAYERSONLY);
	configRegisterInt("Mod.MeleeCombos", &g_ModOptions.melee, 0, 1);
	configRegisterInt("Mod.FlinchWhenShot", &g_ModOptions.flinch, 0, 1);
	configRegisterInt("Mod.StartArmed", &g_ModOptions.spawnweapon, SPAWNWEAPON_OFF, SPAWNWEAPON_RANDOM);
	configRegisterInt("Mod.StartArmedFor", &g_ModOptions.spawnweaponwho, MODWHO_EVERYONE, MODWHO_PLAYERSONLY);
	configRegisterFloat("Mod.ThirdPersonDistance", &g_ModOptions.camdist, 60.f, 600.f);
	configRegisterFloat("Mod.ThirdPersonClearance", &g_ModOptions.camclearance, 0.f, 120.f);
	configRegisterFloat("Mod.ThirdPersonBodyFade", &g_ModOptions.camfade, 0.f, 150.f);
	configRegisterFloat("Mod.ThirdPersonSideways", &g_ModOptions.camside, -150.f, 150.f);
	configRegisterFloat("Mod.ThirdPersonForward", &g_ModOptions.camfwd, -150.f, 150.f);
	configRegisterFloat("Mod.ThirdPersonHeight", &g_ModOptions.camheight, -150.f, 150.f);
	configRegisterInt("Mod.SettingsRevision", &g_SettingsRevision, 0, 1000);
	configRegisterInt("Mod.ThirdPersonTether", &g_ModOptions.camtether, MODTETHER_OFF, MODTETHER_MAX);
	configRegisterInt("Mod.ThirdPersonTurnSpeed", &g_ModOptions.camturnspeed, MODTURN_MIN, MODTURN_MAX);
	configRegisterInt("Mod.Bodies", &g_ModOptions.bodies, MODBODIES_OFF, MODBODIES_MAX);
	configRegisterInt("Mod.BodyTime", &g_ModOptions.bodytime, MODBODYTIME_OFF, MODBODYTIME_MAX);
	configRegisterInt("Mod.BodiesDrawn", &g_ModOptions.bodiesdrawn, MODBODIESDRAWN_ALL, MODBODIESDRAWN_MAX);
	configRegisterInt("Mod.GuardsAlerted", &g_ModOptions.guardsalerted, MODALARM_OFF, MODALARM_ON);
	configRegisterInt("Mod.AlertedGuards", &g_ModOptions.alertedguards, MODALARM_GUARDS_MIN, MODALARM_GUARDS_MAX);
	configRegisterInt("Mod.GuardSpawnSpeed", &g_ModOptions.guardspawnspeed, MODALARM_SPEED_MIN, MODALARM_SPEED_MAX);
	configRegisterInt("Mod.GuardWeapons", &g_ModOptions.guardweapons, MODALARM_WEAPONS_STAGE, MODALARM_WEAPONS_RANDOM);
	configRegisterInt("Mod.Akimbo", &g_ModOptions.akimbo, MODAKIMBO_OFF, MODAKIMBO_MAX);
	configRegisterInt("Mod.AkimboTriggers", &g_ModOptions.akimbotriggers, 0, 1);
	configRegisterInt("Mod.ExplosionShake", &g_ModOptions.explosionshake, 0, 1);
	configRegisterInt("Mod.TranquilizerEffect", &g_ModOptions.tranqeffect, 0, 1);
	configRegisterInt("Mod.CodAiming", &g_ModOptions.codaiming, 0, 1);
	configRegisterInt("Mod.CodAimLock", &g_ModOptions.codaimlock, 0, 1);
	configRegisterInt("Mod.AlarmSound", &g_ModOptions.alarmsound, 0, 1);
	configRegisterInt("Mod.CleanTextOutlines", &g_ModOptions.cleantext, 0, 1);
	configRegisterInt("Mod.CameraTilt", &g_ModOptions.cameratilt, MODTILT_OFF, MODTILT_MAX);
	configRegisterInt("Mod.InvertCameraTilt", &g_ModOptions.tiltinvert, 0, 1);
	configRegisterInt("Mod.ForwardAndBackTilt", &g_ModOptions.tiltforward, 0, 1);
	configRegisterInt("Mod.GunSwayWithTilt", &g_ModOptions.gunsway, 0, 1);
	configRegisterInt("Mod.RandomizerSeed", &g_ModOptions.randomseed, 0, S32_MAX);
	configRegisterInt("Mod.RandomizerVersion", &g_ModOptions.randomversion, 1, S32_MAX);
	configRegisterInt("Mod.RandomizerEndless", &g_ModOptions.randomendless, 0, 1);
	configRegisterInt("Mod.EndlessBest", &g_ModOptions.endlessbest, 0, S32_MAX);
	// The Randomizer run: one room at a time across every map. See modrun.c.
	configRegisterInt("Mod.RunMapPool", &g_ModOptions.runpool, 0, MODRUN_POOL_MAX);
	configRegisterInt("Mod.RunDifficulty", &g_ModOptions.rundifficulty, DIFF_A, DIFF_PA);
	configRegisterInt("Mod.RunSealRooms", &g_ModOptions.runseal, 0, 1);
	configRegisterInt("Mod.RunRoomSize", &g_ModOptions.runroomsize, MODRUN_ROOMS_NORMAL, MODRUN_ROOMS_LARGE);
	configRegisterInt("Mod.RunTintOutside", &g_ModOptions.runtint, 0, 1);
	configRegisterInt("Mod.RunGuardsWalkIn", &g_ModOptions.runwalkin, 0, 1);
	configRegisterInt("Mod.RunBestScore", &g_ModOptions.runbestscore, 0, S32_MAX);
	configRegisterInt("Mod.RunBestRooms", &g_ModOptions.runbestrooms, 0, S32_MAX);
	configRegisterInt("Mod.DisableFog", &g_ModOptions.nofog, 0, 1);
	configRegisterInt("Mod.XblaReflectCutoff", &g_ModOptions.xblareflectcutoff, 0, 1);
	configRegisterInt("Mod.GlareClip", &g_ModOptions.glareclip, 0, 1);
	configRegisterInt("Mod.FlashLighting", &g_ModOptions.flashlighting, 0, 2);
	configRegisterInt("Mod.GeMuzzleFlashLight", &g_ModOptions.muzzleflashlight, 0, 1);
	configRegisterInt("Mod.GeShotLightsDim", &g_ModOptions.geroomdim, 0, 1);
	// Enhancements On/Off: the settings put away while off. See optionsmenu.c.
	configRegisterString("Mod.EnhancementsSaved", g_ModEnhancementsSaved, MODENHANCE_SAVED_LEN);
	configRegisterString("Mod.EnhancementsKey", g_ModEnhancementsKeyName, sizeof(g_ModEnhancementsKeyName));
	configRegisterString("Mod.HdAssetsSaved", g_ModHdAssetsSaved, MODHDASSETS_SAVED_LEN);
	configRegisterString("Mod.HdAssetsKey", g_ModHdAssetsKeyName, sizeof(g_ModHdAssetsKeyName));
	// Glass See-Through: how much of its clear look a distant window keeps. See modoptions.c.
	configRegisterInt("Mod.GlassSeeThrough", &g_ModOptions.glassseethrough, 0, 100);
	// Clip Decals at Edges: wall hits cut to the surface under them. See wallhitclip.c.
	configRegisterInt("Mod.DecalEdgeClip", &g_ModOptions.decalclip, 0, 1);
	configRegisterInt("Mod.SmoothText", &g_ModOptions.smoothtext, 0, 1);
	configRegisterInt("Mod.EnhanceTextures", &g_ModOptions.enhancetextures, MODENHANCE_OFF, MODENHANCE_MAX);
	configRegisterInt("Mod.VividColours", &g_ModOptions.vividcolours, MODVIVID_OFF, MODVIVID_MAX);
	configRegisterInt("Mod.BlackLevel", &g_ModOptions.blacklevel, MODBLACK_OFF, MODBLACK_MAX);
	configRegisterInt("Mod.MissionRespawn", &g_ModOptions.missionrespawn, 0, 1);
	configRegisterInt("Mod.SkipDeathScreen", &g_ModOptions.skipdeathscreen, 0, 1);
	// online only: whether a match allows third person (a Room Rule, netrules.c)
	configRegisterInt("Mod.NetThirdPerson", &g_ModNetThirdPerson, 0, 1);
	configRegisterInt("Mod.SitInChairs", &g_ModOptions.sitinchairs, 0, 1);
	configRegisterInt("Mod.KillFeed", &g_ModOptions.killfeed, -1, 1); // -1 on online only, 0 off, 1 on (killfeed.c)
	configRegisterInt("Mod.QuickWeaponSwap", &g_ModOptions.quickweaponswap, 0, 1);
	configRegisterInt("Mod.MissionLives", &g_ModOptions.missionlives, MODLIVES_UNLIMITED, MODLIVES_MAX);
	configRegisterInt("Mod.SpectateStart", &g_ModSpectateStart, 0, 1);
	configRegisterFloat("Mod.SpectateSpeed", &g_ModSpectateSpeed, 1.f, 200.f);
	// Recording is not a mission setting any more - it is what Ghost Trials
	// does - so the lowest this goes is Record Only. A config written when Off
	// was a choice clamps up to it rather than leaving trials recording
	// nothing.
	configRegisterInt("Mod.GhostTimeTrial", &g_ModGhostMode, MODGHOST_RECORD, MODGHOST_RACE);
	// Up to Chosen, not My Best. The range stopped one short of the last pick,
	// so choosing Chosen Ghosts was clamped back to My Best Only the moment
	// the config was read - the menu offered a mode the file could not hold.
	configRegisterInt("Mod.GhostOpponent", &g_ModGhostPick, MODGHOSTPICK_FASTEST, MODGHOSTPICK_CHOSEN);
	configRegisterInt("Mod.GhostVisibility", &g_ModGhostAlpha, 8, 254);
	configRegisterInt("Mod.GhostSplitTimes", &g_ModGhostSplits, 0, 1);
	configRegisterInt("Mod.GhostRacers", &g_ModGhostMaxRacers, 1, MODGHOST_MAXRACERS);

	// The trial character, as a Combat Simulator body index plus one. Zero is
	// Joanna. The ceiling is the table's length rather than one less, because
	// the value stored is the index plus one; anything past it is clamped
	// where it is used, since mpGetBodyId() reads off the end of its array for
	// the value just above the last valid one.
	// The table is as long as the list can be (MAX_MPBODIES), since GoldenEye's
	// characters take it past the stock 61 (gebean.c).
	configRegisterInt("Mod.GhostCharacter", &g_ModGhostBody, 0, MAX_MPBODIES);
	configRegisterInt("Mod.GhostCharacterHead", &g_ModGhostHead, 0, 255);

	// Who the Carrington Institute is walked as, stored the same way.
	configRegisterInt("Mod.InstituteCharacter", &g_ModCiBody, 0, MAX_MPBODIES);
	configRegisterInt("Mod.HandsMatchBody", &g_HandTintMode, 0, 2);
	configRegisterInt("Mod.InstituteCharacterHead", &g_ModCiHead, 0, 255);
	configRegisterInt("Mod.CharacterMissionDefault", &g_ModCiMissionDefault, 0, 1);
	configRegisterInt("Mod.CharacterFilter", &g_ModCiCharFilter, 0, MODGHOST_CHRSET_ALL);

	// The leaderboard account. The PIN is stored as typed, which is what a PIN
	// with no password behind it amounts to - it is a claim on a name on a
	// game leaderboard, not a credential worth protecting on disk. It travels
	// over TLS and the server rate limits guesses, which is where the actual
	// protection is.
	// + 1: the size counts the terminator, and without it an 8 digit PIN came
	// back from pd.ini a digit short
	configRegisterString("Mod.GhostUser", g_GhostNetUser, GHOSTNET_MAXUSER + 1);
	configRegisterString("Mod.GhostPin", g_GhostNetPin, GHOSTNET_MAXPIN + 1);

	// The accounts this machine remembers besides the active one. Numbered
	// from two so that Mod.GhostUser stays the one in use and a pd.ini written
	// before there was a chooser still signs the same person in.
	for (s32 i = 0; i < GHOSTNET_MAXACCOUNTS - 1; i++) {
		char key[32];

		snprintf(key, sizeof(key), "Mod.GhostUser%d", i + 2);
		configRegisterString(key, g_GhostNetSavedUser[i], GHOSTNET_MAXUSER + 1);

		snprintf(key, sizeof(key), "Mod.GhostPin%d", i + 2);
		configRegisterString(key, g_GhostNetSavedPin[i], GHOSTNET_MAXPIN + 1);

		// Each remembered account keeps its own character, in the same range
		// as the active one above. Without these, switching accounts brought
		// the name back and left whoever the last account was being played as
		// wearing it.
		snprintf(key, sizeof(key), "Mod.GhostCharacter%d", i + 2);
		configRegisterInt(key, &g_GhostNetSavedBody[i], 0, 61);

		snprintf(key, sizeof(key), "Mod.GhostCharacterHead%d", i + 2);
		configRegisterInt(key, &g_GhostNetSavedHead[i], 0, 255);
	}
	configRegisterString("Mod.GhostServer", g_GhostNetUrl, sizeof(g_GhostNetUrl) - 1);
	// Empty for the releases this build's channel points at. See the note in
	// update.c for what setting it means.
	configRegisterString("Mod.UpdateServer", g_UpdateUrl, sizeof(g_UpdateUrl) - 1);

	for (s32 j = 0; j < MAX_LOCAL_PLAYERS; ++j) {
		const s32 i = j + 1;
		configRegisterFloat(strFmt("Game.Player%d.FovY", i), &g_PlayerExtCfg[j].fovy, 5.f, 175.f);
		configRegisterInt(strFmt("Game.Player%d.FovAffectsZoom", i), &g_PlayerExtCfg[j].fovzoom, 0, 1);
		configRegisterInt(strFmt("Game.Player%d.MouseAimMode", i), &g_PlayerExtCfg[j].mouseaimmode, 0, 1);
		configRegisterFloat(strFmt("Game.Player%d.MouseAimSpeedX", i), &g_PlayerExtCfg[j].mouseaimspeedx, 0.f, 10.f);
		configRegisterFloat(strFmt("Game.Player%d.MouseAimSpeedY", i), &g_PlayerExtCfg[j].mouseaimspeedy, 0.f, 10.f);
		configRegisterFloat(strFmt("Game.Player%d.RadialMenuSpeed", i), &g_PlayerExtCfg[j].radialmenuspeed, 0.f, 10.f);
		configRegisterFloat(strFmt("Game.Player%d.CrosshairSway", i), &g_PlayerExtCfg[j].crosshairsway, 0.f, 10.f);
		configRegisterFloat(strFmt("Game.Player%d.CrosshairEdgeBoundary", i), &g_PlayerExtCfg[j].crosshairedgeboundary, 0.0f, 1.0f);
		configRegisterInt(strFmt("Game.Player%d.CrouchMode", i), &g_PlayerExtCfg[j].crouchmode, 0, CROUCHMODE_TOGGLE_ANALOG);
		configRegisterInt(strFmt("Game.Player%d.ExtendedControls", i), &g_PlayerExtCfg[j].extcontrols, 0, 1);
		configRegisterUInt(strFmt("Game.Player%d.CrosshairColour", i), &g_PlayerExtCfg[j].crosshaircolour, 0, 0xFFFFFFFF);
		configRegisterUInt(strFmt("Game.Player%d.CrosshairSize", i), &g_PlayerExtCfg[j].crosshairsize, 0, 4);
		configRegisterInt(strFmt("Game.Player%d.CrosshairHealth", i), &g_PlayerExtCfg[j].crosshairhealth, 0, CROSSHAIR_HEALTH_ON_WHITE);
		configRegisterInt(strFmt("Game.Player%d.UseKeyReloads", i), &g_PlayerExtCfg[j].usereloads, 0, false);
		configRegisterInt(strFmt("Game.Player%d.GoldenEyeMpLook", i), &g_PlayerExtCfg[j].gemplook, 0, 2);
	}
}
