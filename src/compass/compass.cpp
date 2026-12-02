#include "compass.h"
#include "compass_textures.h"
#include "plugin_helpers.h"
#include "plugin_config.h"
#include "../aob_patterns.h"
#include "../compass_fields.h"
#include "Engine_classes.hpp"
#include "ChimeraUI_classes.hpp"
#include "../layout/layout.h"
#include "object_ref.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <vector>

namespace Compass
{
	// ---------------------------------------------------------------------------
	// Hook state
	// ---------------------------------------------------------------------------

	static IPluginHooks* g_hooks = nullptr;
	static IPluginSelf*  g_self  = nullptr;

	// ---------------------------------------------------------------------------
	// Viewport draw hook (optional AOB path)
	// ---------------------------------------------------------------------------

	using ViewportDraw_t = void(__fastcall*)(void*, void*, void*);
	static ViewportDraw_t g_originalViewportDraw = nullptr;
	static HookHandle     g_viewportDrawHook     = nullptr;

	// Filled in by ResolvePatterns during OnPluginLoadHooks; 0 means the pattern
	// missed on this build and the compass simply will not draw.
	static uintptr_t      g_viewportDrawAddr     = 0;

	// ---------------------------------------------------------------------------
	// Cardinal direction table
	// ---------------------------------------------------------------------------

	struct Cardinal
	{
		const wchar_t* label;
		float worldYaw;
	};

	static constexpr Cardinal CARDINALS[] = {
		{L"N", 0.0f}, {L"NE", 45.0f}, {L"E", 90.0f},
		{L"SE", 135.0f}, {L"S", 180.0f}, {L"SW", 225.0f},
		{L"W", 270.0f}, {L"NW", 315.0f},
	};

	static SDK::UTexture* GetPoiTexture(Layout::PoiType type)
	{
		switch (type)
		{
		case Layout::PoiType::Antena: return s_tex.antena.Get();
		case Layout::PoiType::AbandonedBase: return s_tex.abandonedBase.Get();
		case Layout::PoiType::Cave: return s_tex.cave.Get();
		case Layout::PoiType::Obelisk: return s_tex.obelisk.Get();
		default: return nullptr;
		}
	}

	// ---------------------------------------------------------------------------
	// Cached draw config -- refreshed on OnConfigChanged to avoid per-frame INI reads.
	// IsEnabled() is the only value kept as a direct read (it's checked once per
	// frame in the hook and benefits from immediate response to disable).
	// ---------------------------------------------------------------------------

	struct DrawConfig
	{
		bool enabled; // cached for the tick; the draw hook reads IsEnabled itself
		bool textOnly;
		float scale;
		float posY;
		float widthFraction;
		int entityScanInterval;
		int playerScanInterval;
		SDK::FLinearColor lineColor;
		CompassConfig::EntitySettings players;
		CompassConfig::EntitySettings cores;
		CompassConfig::MarkerSettings markers;
		CompassConfig::FoundableSettings foundables;
		CompassConfig::EntitySettings enemies;
		CompassConfig::EntitySettings customPins;
	};

	static DrawConfig s_cfg = {};

	static void RefreshConfig()
	{
		s_cfg.enabled = CompassConfig::Config::IsEnabled();
		s_cfg.textOnly = CompassConfig::Config::IsTextOnly() || !g_addRef;
		s_cfg.scale = CompassConfig::Config::GetScale();
		s_cfg.posY = CompassConfig::Config::GetPosY();
		s_cfg.widthFraction = CompassConfig::Config::GetWidthFraction();
		s_cfg.entityScanInterval = CompassConfig::Config::GetEntityScanInterval();
		s_cfg.playerScanInterval = CompassConfig::Config::GetPlayerScanInterval();
		CompassConfig::Config::GetLineColor(
			s_cfg.lineColor.R, s_cfg.lineColor.G, s_cfg.lineColor.B, s_cfg.lineColor.A);
		// A feature that is off keeps its section unread and its markers hidden.
		s_cfg.players = CompassFields::PlayerMarkers.On()
			? CompassConfig::Config::GetPlayers() : CompassConfig::EntitySettings{};
		s_cfg.cores = CompassFields::BaseCoreMarkers.On()
			? CompassConfig::Config::GetBaseCores() : CompassConfig::EntitySettings{};
		s_cfg.markers = CompassConfig::Config::GetMarkers();
		s_cfg.foundables = CompassFields::FoundableMarkers.On()
			? CompassConfig::Config::GetFoundables() : CompassConfig::FoundableSettings{};
		s_cfg.enemies = CompassFields::EnemyMarkers.On()
			? CompassConfig::Config::GetEnemies() : CompassConfig::EntitySettings{};
		s_cfg.customPins = CompassFields::CustomPinMarkers.On()
			? CompassConfig::Config::GetCustomPins() : CompassConfig::EntitySettings{};
	}

	// ---------------------------------------------------------------------------
	// Throttled entity cache (time-based, driven by OnTick not frame count)
	// ---------------------------------------------------------------------------

	static float s_scanAccum = 0.0f;
	static float s_playerScanAccum = 0.0f;
	static float s_texRetryAccum = 0.0f;
	static int s_texRetries = 0; // reload attempts from OnTick; reset each world

	// ---------------------------------------------------------------------------
	// GatherPlayersData -- direct call to UCrMapManuSubsystem::GatherPlayersData
	// ---------------------------------------------------------------------------
	// Calling this before ScanPlayerMarkers forces the subsystem to refresh its
	// PlayersMarkerDataContainer immediately, rather than waiting for the game to
	// set bMapMenuOpen and process it on the next gameplay tick.
	// ---------------------------------------------------------------------------

	using GatherPlayersData_t = void(__fastcall*)(void* thisSubsystem);
	static GatherPlayersData_t g_gatherPlayersDataFn = nullptr;
	static ObjectRef<SDK::UObject> g_mapManuSubsystem;
	// The ServerSetMapMenuOpened function object, looked up once.
	static ObjectRef<SDK::UObject> g_mapOpenRpcFn;
	static bool s_mapOpenRpcMissing = false; // the lookup found nothing, this world

	// Filled in by ResolvePatterns; 0 means the pattern missed on this build and
	// player markers fall back to the game's own once-per-tick refresh.
	static uintptr_t g_gatherPlayersDataAddr = 0;

	// Filled in by ResolvePatterns, handed to the texture cache by Install.
	static uintptr_t g_addRefAddr = 0;
	static uintptr_t g_releaseRefAddr = 0;

	static bool CallGatherPlayersData(GatherPlayersData_t fn, void* subsystem)
	{
		__try
		{
			fn(subsystem);
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	// GatherPlayersData fills the subsystem's marker data, which only the server
	// may write: on a client the engine's authority checks fire and nothing is
	// added, the replicated data is read as it is. Standalone and listen server
	// only; Unknown (no actor yet) and a null NetMode skip as well.
	static bool ShouldGatherPlayers(SDK::UWorld* world)
	{
		static SDK::UWorld* s_skipWorld = nullptr;

		const EPluginNetMode mode = (g_hooks && g_hooks->NetMode) ? g_hooks->NetMode->GetNetMode()
		                                                         : EPluginNetMode::Unknown;
		if (mode == EPluginNetMode::Standalone || mode == EPluginNetMode::ListenServer)
			return true;

		// Unknown is transient early in a world; the line is written once per
		// world, for the mode that settled.
		if (mode != EPluginNetMode::Unknown && world != s_skipWorld)
		{
			s_skipWorld = world;
			LOG_INFO("[Compass] GatherPlayersData skipped: net mode %s",
			         mode == EPluginNetMode::Client ? "Client"
			         : mode == EPluginNetMode::DedicatedServer ? "DedicatedServer" : "Unknown");
		}
		return false;
	}

	static SDK::UObject* FindMapManuSubsystem(SDK::UWorld* world)
	{
		SDK::TUObjectArray* arr = SDK::UObject::GObjects.GetTypedPtr();
		if (!arr) return nullptr;

		try
		{
			for (int32_t i = 0; i < arr->NumElements; ++i)
			{
				SDK::UObject* obj = arr->GetByIndex(i);
				if (!obj || !obj->Class) continue;
				if (obj->Outer != static_cast<SDK::UObject*>(world)) continue;

				std::string className = obj->Class->GetName();
				if (className == "CrMapManuSubsystem")
					return obj;
			}
		}
		catch (...)
		{
		}

		return nullptr;
	}

	static std::vector<Layout::BaseCoreEntry> s_cores;
	static std::vector<Layout::MarkerEntry> s_markers; // all visible POIs (incl. caves)
	static std::vector<Layout::FoundableEntry> s_foundables;
	static std::vector<Layout::EnemyEntry> s_enemies;
	static std::vector<Layout::PlayerMarkerEntry> s_playerMarkers;
	static std::vector<Layout::CustomPinEntry> s_customPins;
	static bool s_isChimeraMain = false; // set by OnAnyWorldBeginPlay, cleared by OnBeforeWorldEndPlay
	static bool s_setMapMenuOpen = false; // bMapMenuOpen was clear and the compass set it, this world
	static bool s_mapOpen = false;        // the game's map is on screen
	static void ReleaseMapData(SDK::UWorld* world);

	// A server was told this player has the map open because the compass said so.
	static bool s_serverMapOpenSent = false;
	static bool s_mapWasOpen = false;
	// The request is repeated, because the game sends its own "closed" when the
	// player closes the map.
	constexpr float kServerMapResendSeconds = 2.0f;
	static float s_serverMapResendAccum = kServerMapResendSeconds;

	// The compass is on in the config and at least one marker type the map data
	// feeds is too.
	static bool AnyMapMarkerConfigured()
	{
		return s_cfg.enabled && (s_cfg.players.enabled || s_cfg.cores.enabled || s_cfg.foundables.enabled);
	}

	static void RefreshEntities(SDK::UWorld* world)
	{
		LOG_TRACE("[Compass] RefreshEntities: world=%p", static_cast<void*>(world));

		const bool wantsMapData = (CompassFields::PlayerMarkers.On() || CompassFields::BaseCoreMarkers.On()
			|| CompassFields::FoundableMarkers.On()) && AnyMapMarkerConfigured();
		if (wantsMapData)
		{
			try { Layout::EnsureMapHelper(world); }
			catch (...) { LOG_WARN("[Compass] Exception in EnsureMapHelper -- ignored"); }
		}
		else
		{
			// Markers or the compass switched off in the config while playing.
			ReleaseMapData(world);
		}

		LOG_TRACE("[Compass] >> ScanBaseCores...");
		if (CompassFields::BaseCoreMarkers.On())
		{
			try { s_cores = Layout::ScanBaseCores(world); }
			catch (...)
			{
				LOG_WARN("[Compass] Exception in ScanBaseCores -- cache cleared");
				s_cores.clear();
			}
		}
		LOG_TRACE("[Compass] >> ScanBaseCores done (%d)", static_cast<int>(s_cores.size()));

		LOG_TRACE("[Compass] >> ScanMarkers...");
		try { s_markers = Layout::ScanMarkers(world); }
		catch (...)
		{
			LOG_WARN("[Compass] Exception in ScanMarkers -- cache cleared");
			s_markers.clear();
		}
		LOG_TRACE("[Compass] >> ScanMarkers done (%d)", static_cast<int>(s_markers.size()));

		LOG_TRACE("[Compass] >> ScanFoundables...");
		if (CompassFields::FoundableMarkers.On())
		{
			try { s_foundables = Layout::ScanFoundables(world); }
			catch (...)
			{
				LOG_WARN("[Compass] Exception in ScanFoundables -- cache cleared");
				s_foundables.clear();
			}
		}
		LOG_TRACE("[Compass] >> ScanFoundables done (%d)", static_cast<int>(s_foundables.size()));

		LOG_TRACE("[Compass] >> ScanEnemies...");
		if (CompassFields::EnemyMarkers.On())
		{
			try { s_enemies = Layout::ScanEnemies(world); }
			catch (...)
			{
				LOG_WARN("[Compass] Exception in ScanEnemies -- cache cleared");
				s_enemies.clear();
			}
		}
		LOG_TRACE("[Compass] >> ScanEnemies done (%d)", static_cast<int>(s_enemies.size()));

		LOG_TRACE("[Compass] >> ScanCustomPins...");
		if (CompassFields::CustomPinMarkers.On())
		{
			try { s_customPins = Layout::ScanCustomPins(world); }
			catch (...)
			{
				LOG_WARN("[Compass] Exception in ScanCustomPins -- cache cleared");
				s_customPins.clear();
			}
		}
		LOG_TRACE("[Compass] >> ScanCustomPins done (%d)", static_cast<int>(s_customPins.size()));

		// HLOD fallback: appends distant markers/cores not yet in the streaming radius.
		// Deduplicates against already-found real actor entries by proximity.
		LOG_TRACE("[Compass] >> ScanHLOD...");
		try { Layout::ScanHLOD(world, s_markers, s_cores); }
		catch (...) { LOG_WARN("[Compass] Exception in ScanHLOD -- ignored"); }
		LOG_TRACE("[Compass] >> ScanHLOD done (markers=%d cores=%d after merge)",
		          static_cast<int>(s_markers.size()), static_cast<int>(s_cores.size()));

		int caveCount = 0;
		for (const auto& m : s_markers)
			if (m.type == Layout::PoiType::Cave) ++caveCount;

		int bodyCount = 0, droneCount = 0;
		for (const auto& f : s_foundables)
		{
			if (f.type == Layout::FoundableType::DeadBody) ++bodyCount;
			else if (f.type == Layout::FoundableType::Drone) ++droneCount;
		}
		LOG_TRACE(
			"[Compass] Scan complete: %d players, %d cores, %d POIs (%d caves), %d bodies, %d drones, %d enemies, %d custompins",
			static_cast<int>(s_playerMarkers.size()), static_cast<int>(s_cores.size()),
			static_cast<int>(s_markers.size()), caveCount, bodyCount, droneCount, static_cast<int>(s_enemies.size()),
			static_cast<int>(s_customPins.size()));

		// Signal the subsystem AFTER reading so the next gameplay tick (which runs
		// before our next PostRender) sees the flag and refreshes its data in time
		// for our next scan. Setting it before the reads would only affect the tick
		// AFTER this frame anyway, making it equivalent but less clear in intent.
		if (!wantsMapData)
			return;
		SDK::APlayerController* localPC = SDK::UGameplayStatics::GetPlayerController(world, 0);
		uint8_t* mapMenuOpen = CompassFields::MapMenuOpen.In(localPC);
		if (mapMenuOpen && !*mapMenuOpen)
		{
			*mapMenuOpen = 1;
			s_setMapMenuOpen = true;
		}
	}

	// ---------------------------------------------------------------------------
	// Features switched while running -- the loader can turn any of them off or
	// back on at any time, so the tick compares and puts things in order.
	// ---------------------------------------------------------------------------

	enum : unsigned
	{
		kCompass    = 1u << 0,
		kPlayers    = 1u << 1,
		kBaseCores  = 1u << 2,
		kFoundables = 1u << 3,
		kEnemies    = 1u << 4,
		kCustomPins = 1u << 5,
		kMapData    = kPlayers | kBaseCores | kFoundables, // the ones that set bMapMenuOpen
		kEverything = (1u << 6) - 1,
	};

	static unsigned s_activeFeatures = kEverything;

	// What is running now; nothing while the whole compass is off.
	static unsigned ActiveFeatures()
	{
		if (!CompassFields::WholeCompass.On())
			return 0;
		return kCompass
			| (CompassFields::PlayerMarkers.On() ? kPlayers : 0u)
			| (CompassFields::BaseCoreMarkers.On() ? kBaseCores : 0u)
			| (CompassFields::FoundableMarkers.On() ? kFoundables : 0u)
			| (CompassFields::EnemyMarkers.On() ? kEnemies : 0u)
			| (CompassFields::CustomPinMarkers.On() ? kCustomPins : 0u);
	}

	static void ClearEntityCaches()
	{
		s_cores.clear();
		s_markers.clear();
		s_foundables.clear();
		s_enemies.clear();
		s_playerMarkers.clear();
		s_customPins.clear();

		g_mapManuSubsystem.Reset();
		g_mapOpenRpcFn.Reset();
		s_mapOpenRpcMissing = false;

		// Scan on the next tick.
		s_scanAccum = 9999.0f;
		s_playerScanAccum = 9999.0f;
	}

	// Clears bMapMenuOpen again if the compass set it. With the map on screen the
	// flag is the game's.
	static void RestoreMapMenuOpen(SDK::UWorld* world)
	{
		if (s_setMapMenuOpen && !s_mapOpen && world)
		{
			SDK::APlayerController* localPC = SDK::UGameplayStatics::GetPlayerController(world, 0);
			if (uint8_t* mapMenuOpen = CompassFields::MapMenuOpen.In(localPC))
				*mapMenuOpen = 0;
		}
		s_setMapMenuOpen = false;
	}

	static bool SendServerMapOpen(SDK::UWorld* world, bool open)
	{
		SDK::APlayerController* pc = SDK::UGameplayStatics::GetPlayerController(world, 0);
		if (!pc || !pc->IsA(SDK::ACrPlayerControllerBase::StaticClass()) || !g_hooks || !g_hooks->ObjectWalker)
			return false;

		PluginMap::ParamsBlock block = PluginMap::ParamsBlockOf(CompassFields::MapOpenRpcSize,
			{ &CompassFields::MapOpenRpcIsOpen });
		uint8_t* isOpen = block.Param("IsOpen");
		if (!isOpen || CompassFields::MapOpenRpcIsOpen.resolvedSize != 1)
			return false;
		*isOpen = open ? 1 : 0;

		void* function = g_mapOpenRpcFn.Get();
		if (!function)
		{
			// A lookup that failed is not repeated within the world.
			if (s_mapOpenRpcMissing)
				return false;
			function = g_hooks->ObjectWalker->ResolveUFunction("CrPlayerControllerBase", "ServerSetMapMenuOpened");
			if (!function)
			{
				s_mapOpenRpcMissing = true;
				return false;
			}
			g_mapOpenRpcFn.Set(static_cast<SDK::UObject*>(function));
		}
		return function && g_hooks->ObjectWalker->InvokeResolvedUFunction(pc, function, block.Data());
	}

	// Takes the request back. With the map on screen it is the game's.
	static void ReleaseServerMapData(SDK::UWorld* world)
	{
		if (!s_serverMapOpenSent || s_mapOpen || !world || !SendServerMapOpen(world, false))
			return;
		s_serverMapOpenSent = false;
		s_serverMapResendAccum = kServerMapResendSeconds;
		LOG_INFO("[Compass] Server map data no longer requested");
	}

	// The live gameplay world, or null outside gameplay, where there is nothing
	// in the world to put back. False when it cannot be read right now.
	static bool GameplayWorld(SDK::UWorld*& world)
	{
		world = nullptr;
		if (!s_isChimeraMain)
			return true;
		try { world = PluginSdkRuntime::GetWorld(); }
		catch (...) { return false; }
		return world != nullptr;
	}

	// Takes back what the compass changed in the game to get the map data.
	// world is null outside gameplay. Game thread only.
	static void ReleaseMapData(SDK::UWorld* world)
	{
		RestoreMapMenuOpen(world);
		Layout::RemoveStandInHelper(world);
	}

	// A joined client only: single player and a host gather through bMapMenuOpen.
	static bool WantsServerMapData()
	{
		return g_hooks && g_hooks->NetMode && g_hooks->NetMode->GetNetMode() == EPluginNetMode::Client
			&& CompassFields::ServerMapData.On()
			&& (ActiveFeatures() & kMapData)
			&& AnyMapMarkerConfigured();
	}

	// Keeps the request up while the compass wants the data, and once it does not,
	// takes it back, trying again until that is sent. Game thread, every tick.
	static void SyncServerMapData(float deltaSeconds)
	{
		const bool mapJustClosed = s_mapWasOpen && !s_mapOpen;
		s_mapWasOpen = s_mapOpen;
		s_serverMapResendAccum += deltaSeconds;

		// While the net mode cannot be read, nothing is sent either way.
		if (g_hooks && g_hooks->NetMode && g_hooks->NetMode->GetNetMode() == EPluginNetMode::Unknown)
			return;

		const bool wanted = WantsServerMapData();
		if (s_mapOpen || (!wanted && !s_serverMapOpenSent))
			return;

		SDK::UWorld* world = nullptr;
		if (!GameplayWorld(world) || !world)
			return;

		if (!wanted)
		{
			ReleaseServerMapData(world);
			return;
		}
		if (!mapJustClosed && s_serverMapResendAccum < kServerMapResendSeconds)
			return;
		s_serverMapResendAccum = 0.0f;
		if (SendServerMapOpen(world, true) && !s_serverMapOpenSent)
		{
			s_serverMapOpenSent = true;
			LOG_INFO("[Compass] Server map data requested");
		}
	}

	static void SyncFeatures()
	{
		const unsigned active = ActiveFeatures();
		if (active == s_activeFeatures)
			return;

		SDK::UWorld* world = nullptr;
		if (!GameplayWorld(world))
			return;

		if (!(active & kMapData))
			ReleaseMapData(world);
		ClearEntityCaches();

		const bool wasOff = !(s_activeFeatures & kCompass);
		s_activeFeatures = active;

		if (!(active & kCompass))
		{
			// Without ReleaseRef the textures stay held and are used again.
			if (g_releaseRef)
				ReleaseTextures(true);
			return;
		}

		RefreshConfig();
		if (wasOff && s_isChimeraMain)
		{
			s_texRetries = 0;
			s_texRetryAccum = 0.0f;
			LoadAllTextures(true);
		}
	}

	// ---------------------------------------------------------------------------
	// OnTick -- game-thread tick; drives all entity scanning so DrawCompass is
	// purely read + draw with no world traversal on the render path.
	// ---------------------------------------------------------------------------

	static void OnTick(float deltaSeconds)
	{
		SyncFeatures();
		SyncServerMapData(deltaSeconds);
		if (!CompassFields::WholeCompass.On()) return;
		if (!s_isChimeraMain) return;

		SDK::UWorld* world = nullptr;
		try { world = PluginSdkRuntime::GetWorld(); }
		catch (...) { return; }
		if (!world) return;

		// Player scan (fast interval).
		s_playerScanAccum += deltaSeconds;
		const float playerScanInterval = s_cfg.playerScanInterval / 60.0f;
		if (CompassFields::PlayerMarkers.On() && s_playerScanAccum >= playerScanInterval)
		{
			s_playerScanAccum = 0.0f;

			if (g_gatherPlayersDataFn && ShouldGatherPlayers(world))
			{
				SDK::UObject* subsystem = g_mapManuSubsystem.Get();
				if (!subsystem || subsystem->Outer != static_cast<SDK::UObject*>(world))
				{
					subsystem = FindMapManuSubsystem(world);
					g_mapManuSubsystem.Set(subsystem);
				}

				if (subsystem && !CallGatherPlayersData(g_gatherPlayersDataFn, subsystem))
				{
					LOG_WARN("[Compass] Exception in GatherPlayersData -- resetting subsystem cache");
					g_mapManuSubsystem.Reset();
				}
			}

			try { s_playerMarkers = Layout::ScanPlayerMarkers(world); }
			catch (...)
			{
				LOG_WARN("[Compass] Exception in ScanPlayerMarkers -- cache cleared");
				s_playerMarkers.clear();
			}
		}

		// A texture that is gone (never expected with the strong reference held)
		// is loaded again here, on the game thread; the draw path only skips it.
		if (!s_cfg.textOnly && g_addRef)
		{
			s_texRetryAccum += deltaSeconds;
			if (s_texRetryAccum >= 2.0f)
			{
				s_texRetryAccum = 0.0f;
				if (s_texRetries < 3 && AnyTextureMissing())
				{
					++s_texRetries;
					LoadAllTextures(false);
				}
			}
		}

		// Full entity scan (slow interval).
		s_scanAccum += deltaSeconds;
		const float scanInterval = s_cfg.entityScanInterval / 60.0f;
		if (s_scanAccum >= scanInterval)
		{
			s_scanAccum = 0.0f;
			RefreshEntities(world);
		}
	}

	// ---------------------------------------------------------------------------
	// Compass drawing
	// ---------------------------------------------------------------------------

	static void DrawCompass(SDK::AHUD* hud, SDK::UCanvas* canvas, SDK::UWorld* world)
	{
		const bool textOnly = s_cfg.textOnly || !CompassFields::IconTextures.On();

		SDK::APlayerController* pc = hud->GetOwningPlayerController();
		if (!pc)
			return;
		
		SDK::APawn* localPawn = pc->K2_GetPawn();
		SDK::FVector playerLoc = localPawn ? localPawn->K2_GetActorLocation() : SDK::FVector{};

		SDK::FRotator controlRot = pc->GetControlRotation();
		// rawYaw: UE-space (0 = East). Used for entity bearing math.
		// yaw:    compass-convention (0 = North). Used for cardinal placement.
		const float rawYaw = static_cast<float>(controlRot.Yaw);
		const float yaw = rawYaw + 90.0f;

		const float scale = s_cfg.scale;
		const float posY = s_cfg.posY;
		const float halfWidth = canvas->SizeX * 0.5f * s_cfg.widthFraction * scale;
		const float centerX = canvas->SizeX * 0.5f;
		const float left = centerX - halfWidth;
		const float right = centerX + halfWidth;

		// One-time config dump to help diagnose sizing/position issues
		static bool s_firstDraw = true;
		if (s_firstDraw)
		{
			s_firstDraw = false;
			LOG_INFO("[Compass] First draw -- scale=%.2f posY=%.1f widthFraction=%.2f scanInterval=%d canvas=%dx%d",
			         scale, posY, s_cfg.widthFraction, s_cfg.entityScanInterval,
			         static_cast<int>(canvas->SizeX), static_cast<int>(canvas->SizeY));
		}

		SDK::UFont* labelFont = SDK::UEngine::GetEngine() ? SDK::UEngine::GetEngine()->LargeFont : nullptr;
		SDK::UFont* entityFont = labelFont; // same font as cardinals for bigger entity text

		// --- Helper: world position -> compass screenX ---
		auto ToScreenX = [&](const SDK::FVector& pos) -> float
		{
			const float dx = pos.X - playerLoc.X;
			const float dy = pos.Y - playerLoc.Y;
			float delta = atan2f(dy, dx) * (180.0f / 3.14159265358979f) - rawYaw;
			while (delta > 180.0f) delta -= 360.0f;
			while (delta < -180.0f) delta += 360.0f;
			return centerX + (delta / 90.0f) * halfWidth;
		};

		auto InBounds = [&](float x) { return x >= left && x <= right; };

		// --- Colors ---
		static constexpr SDK::FLinearColor white{1.0f, 1.0f, 1.0f, 0.9f};
		static constexpr SDK::FLinearColor dimWhite{1.0f, 1.0f, 1.0f, 0.4f};
		static constexpr SDK::FLinearColor yellow{1.0f, 0.85f, 0.0f, 1.0f};
		static constexpr SDK::FLinearColor colPlayer{0.3f, 0.8f, 1.0f, 1.0f}; // cyan
		static constexpr SDK::FLinearColor colCore{1.0f, 0.5f, 0.0f, 1.0f}; // orange
		static constexpr SDK::FLinearColor colMarker{1.0f, 1.0f, 0.0f, 1.0f}; // yellow
		static constexpr SDK::FLinearColor colBody{0.7f, 0.7f, 0.7f, 1.0f}; // grey
		static constexpr SDK::FLinearColor colDrone{0.4f, 0.9f, 0.5f, 1.0f}; // green
		static constexpr SDK::FLinearColor colEnemy{1.0f, 0.15f, 0.15f, 1.0f}; // red
		static constexpr SDK::FLinearColor black1{0.0f, 0.0f, 0.0f, 1.0f};

		// --- Horizontal compass line ---
		// DrawLine ignores alpha (uses FBatchedElements which has no translucent blend).
		// DrawRect uses FCanvasTileItem with SE_BLEND_Translucent, so alpha works.
		const float lineH = 1.5f * scale;
		hud->DrawRect(s_cfg.lineColor, left, posY - lineH * 0.5f, right - left, lineH);

		// --- Cardinal ticks + labels (above the line) ---
		for (const auto& c : CARDINALS)
		{
			float delta = c.worldYaw - yaw;
			while (delta > 180.0f) delta -= 360.0f;
			while (delta < -180.0f) delta += 360.0f;

			const float screenX = centerX + (delta / 90.0f) * halfWidth;
			if (!InBounds(screenX)) continue;

			// Tick crossing the line
			hud->DrawLine(screenX, posY - 6.0f * scale, screenX, posY + 4.0f * scale, white, 1.0f * scale);

			// Label above the tick
			SDK::FString label(c.label);
			SDK::FVector2D sz = canvas->K2_TextSize(labelFont, label, {scale, scale});
			canvas->K2_DrawText(labelFont, label,
			                    {screenX - sz.X * 0.5f, posY - 9.0f * scale - sz.Y},
			                    {scale, scale}, white, 0.0f,
			                    {0.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 0.0f},
			                    false, false, true, black1);
		}

		// --- Center notch (current heading, above the line) ---
		hud->DrawLine(centerX, posY - 22.0f * scale, centerX, posY + 6.0f * scale, yellow, 2.5f * scale);

		// --- Config: per-entity settings (from cache) ---
		const auto& cfgPlayers = s_cfg.players;
		const auto& cfgCores = s_cfg.cores;
		const auto& cfgMarkers = s_cfg.markers;
		const auto& cfgFoundables = s_cfg.foundables;
		const auto& cfgEnemies = s_cfg.enemies;
		const auto& cfgCustomPins = s_cfg.customPins;

		// --- Helper: distance-based alpha (fade starts at 80% of max) ---
		auto DistAlpha = [](float dist, float maxDist) -> float
		{
			if (maxDist <= 0.0f) return 1.0f;
			const float fadeStart = maxDist * 0.8f;
			if (dist <= fadeStart) return 1.0f;
			if (dist >= maxDist) return 0.0f;
			return (maxDist - dist) / (maxDist - fadeStart);
		};

		// --- Entity markers (below the line) ---

		// Shared edge-fade calculation
		auto EdgeAlpha = [&](float screenX) -> float
		{
			const float edgeFadeZone = halfWidth * 0.12f;
			return fminf(
				fminf((screenX - left) / edgeFadeZone, 1.0f),
				fminf((right - screenX) / edgeFadeZone, 1.0f)
			);
		};

		// Draw icon texture (with text fallback). White tint preserves art colours.
		auto DrawEntityIcon = [&](float screenX, SDK::UTexture* tex,
		                          const wchar_t* fallbackSym, SDK::FLinearColor colour, float alpha)
		{
			if (!InBounds(screenX)) return;
			const float finalAlpha = alpha * EdgeAlpha(screenX);
			if (finalAlpha <= 0.0f) return;

			hud->DrawLine(screenX, posY + 4.0f * scale, screenX, posY + 10.0f * scale, colour, 1.5f * scale);

			if (!textOnly && tex)
			{
				const float iconSize = 22.0f * scale;
				SDK::FLinearColor tint{1.0f, 1.0f, 1.0f, finalAlpha};
				hud->DrawTexture(tex,
				                 screenX - iconSize * 0.5f, posY + 10.0f * scale, iconSize, iconSize,
				                 0.0f, 0.0f, 1.0f, 1.0f,
				                 tint, SDK::EBlendMode::BLEND_Translucent,
				                 1.0f, false, 0.0f, {0.5f, 0.5f});
			}
			else
			{
				colour.A *= finalAlpha;
				const float es = scale * 1.25f;
				SDK::FString s(fallbackSym);
				SDK::FVector2D sz = canvas->K2_TextSize(entityFont, s, {es, es});
				SDK::FLinearColor outline{0.0f, 0.0f, 0.0f, finalAlpha};
				canvas->K2_DrawText(entityFont, s,
				                    {screenX - sz.X * 0.5f, posY + 16.0f * scale},
				                    {es, es}, colour, 0.0f,
				                    {0.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 0.0f},
				                    false, false, true, outline);
			}
		};

		// Draw icon + name label below (used for base cores which have custom names).
		auto DrawEntityIconWithLabel = [&](float screenX, SDK::UTexture* tex,
		                                   const wchar_t* label, SDK::FLinearColor colour, float alpha)
		{
			if (!InBounds(screenX)) return;
			const float finalAlpha = alpha * EdgeAlpha(screenX);
			if (finalAlpha <= 0.0f) return;

			hud->DrawLine(screenX, posY + 4.0f * scale, screenX, posY + 10.0f * scale, colour, 1.5f * scale);

			const float iconSize = 22.0f * scale;

			const bool showIcon = !textOnly && tex;
			if (showIcon)
			{
				SDK::FLinearColor tint{1.0f, 1.0f, 1.0f, finalAlpha};
				hud->DrawTexture(tex,
				                 screenX - iconSize * 0.5f, posY + 10.0f * scale, iconSize, iconSize,
				                 0.0f, 0.0f, 1.0f, 1.0f,
				                 tint, SDK::EBlendMode::BLEND_Translucent,
				                 1.0f, false, 0.0f, {0.5f, 0.5f});
			}

			// Name label below the icon (or below stem if no icon)
			colour.A *= finalAlpha;
			const float es = scale * 1.0f;
			SDK::FString s(label);
			SDK::FVector2D sz = canvas->K2_TextSize(entityFont, s, {es, es});
			SDK::FLinearColor outline{0.0f, 0.0f, 0.0f, finalAlpha};
			const float labelY = posY + 10.0f * scale + (showIcon ? iconSize : 6.0f * scale);
			canvas->K2_DrawText(entityFont, s,
			                    {screenX - sz.X * 0.5f, labelY},
			                    {es, es}, colour, 0.0f,
			                    {0.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 0.0f},
			                    false, false, true, outline);
		};

		// --- POI helpers (used when building the draw queue below) ---
		auto PoiTypeEnabled = [&](Layout::PoiType t) -> bool
		{
			switch (t)
			{
			case Layout::PoiType::Antena: return cfgMarkers.showAntena;
			case Layout::PoiType::AbandonedBase: return cfgMarkers.showAbandonedBase;
			case Layout::PoiType::Cave: return cfgMarkers.showCave;
			case Layout::PoiType::Obelisk: return cfgMarkers.showObelisk;
			default: return false;
			}
		};
		auto PoiSymbol = [](Layout::PoiType t) -> const wchar_t*
		{
			switch (t)
			{
			case Layout::PoiType::Antena: return L"A";
			case Layout::PoiType::AbandonedBase: return L"Ab";
			case Layout::PoiType::Cave: return L"C";
			case Layout::PoiType::Obelisk: return L"Ob";
			default: return L"?";
			}
		};
		auto PoiDistance = [&](Layout::PoiType t) -> float
		{
			switch (t)
			{
			case Layout::PoiType::Antena: return cfgMarkers.antenaDistance;
			case Layout::PoiType::AbandonedBase: return cfgMarkers.abandonedBaseDistance;
			case Layout::PoiType::Cave: return cfgMarkers.caveDistance;
			case Layout::PoiType::Obelisk: return cfgMarkers.obeliskDistance;
			default: return 0.0f;
			}
		};

		// ---------------------------------------------------------------------------
		// Unified draw queue -- all visible entities sorted by distance descending
		// so that the closest entity is always drawn last (rendered on top).
		// ---------------------------------------------------------------------------
		enum class DrawKind : uint8_t { Icon, IconWithLabel };
		struct DrawCall
		{
			float distSq;
			float screenX;
			float alpha;
			SDK::UTexture* tex;
			SDK::FLinearColor colour;
			wchar_t label[64];
			DrawKind kind;
		};
		std::vector<DrawCall> drawQueue;
		drawQueue.reserve(
			s_playerMarkers.size() + s_cores.size() +
			s_markers.size() + s_foundables.size() + s_customPins.size());

		auto PushIcon = [&](float distSq, float sx, SDK::UTexture* tex,
		                    const wchar_t* sym, SDK::FLinearColor col, float alpha)
		{
			DrawCall dc{};
			dc.distSq = distSq; dc.screenX = sx; dc.alpha = alpha;
			dc.tex = tex; dc.colour = col; dc.kind = DrawKind::Icon;
			wcsncpy_s(dc.label, sym, _TRUNCATE);
			drawQueue.push_back(dc);
		};
		auto PushLabel = [&](float distSq, float sx, SDK::UTexture* tex,
		                     const wchar_t* lbl, SDK::FLinearColor col, float alpha)
		{
			DrawCall dc{};
			dc.distSq = distSq; dc.screenX = sx; dc.alpha = alpha;
			dc.tex = tex; dc.colour = col; dc.kind = DrawKind::IconWithLabel;
			wcsncpy_s(dc.label, lbl, _TRUNCATE);
			drawQueue.push_back(dc);
		};

		// Players -- sourced from PlayersMarkerDataContainer (map subsystem), not actor scan.
		// Covers all online players regardless of streaming range.
		if (cfgPlayers.enabled)
		{
			for (const auto& p : s_playerMarkers)
			{
				const float dx = p.location.X - playerLoc.X, dy = p.location.Y - playerLoc.Y;
				const float distSq = dx * dx + dy * dy;
				const float alpha = DistAlpha(sqrtf(distSq), cfgPlayers.distance);
				if (alpha <= 0.0f) continue;
				PushLabel(distSq, ToScreenX(p.location), s_tex.player.Get(), p.playerName.c_str(), colPlayer, alpha);
			}
		}
		if (cfgCores.enabled)
		{
			for (const auto& c : s_cores)
			{
				const float dx = c.location.X - playerLoc.X, dy = c.location.Y - playerLoc.Y;
				const float distSq = dx * dx + dy * dy;
				const float alpha = DistAlpha(sqrtf(distSq), cfgCores.distance);
				if (alpha <= 0.0f) continue;
				PushLabel(distSq, ToScreenX(c.location), s_tex.baseCore.Get(), c.name.c_str(), colCore, alpha);
			}
		}
		// ForgottenEngine and OrbitalLander are filtered out in ScanMarkers.
		if (cfgMarkers.enabled)
		{
			for (const auto& m : s_markers)
			{
				if (!PoiTypeEnabled(m.type)) continue;
				const float dx = m.location.X - playerLoc.X, dy = m.location.Y - playerLoc.Y;
				const float distSq = dx * dx + dy * dy;
				const float alpha = DistAlpha(sqrtf(distSq), PoiDistance(m.type));
				if (alpha <= 0.0f) continue;
				PushIcon(distSq, ToScreenX(m.location), GetPoiTexture(m.type), PoiSymbol(m.type), colMarker, alpha);
			}
		}
		if (cfgFoundables.enabled)
		{
			for (const auto& f : s_foundables)
			{
				const bool isBody = f.type == Layout::FoundableType::DeadBody;
				const bool isDrone = f.type == Layout::FoundableType::Drone;

				if (isBody && !cfgFoundables.showDeadBody) continue;
				if (isDrone && !cfgFoundables.showDrone) continue;

				const float maxDist = isBody ? cfgFoundables.deadBodyDistance : cfgFoundables.droneDistance;
				const float dx = f.location.X - playerLoc.X, dy = f.location.Y - playerLoc.Y;
				const float distSq = dx * dx + dy * dy;
				const float alpha = DistAlpha(sqrtf(distSq), maxDist);
				if (alpha <= 0.0f) continue;
				if (isBody)
					PushIcon(distSq, ToScreenX(f.location), s_tex.body.Get(), L"D", colBody, alpha);
				else
					PushIcon(distSq, ToScreenX(f.location), s_tex.drone.Get(), L"Dr", colDrone, alpha);
			}
		}
		// --- Personal map pins (ACrGameStateBase::PlayerPersonalMarkers) ---
		if (cfgCustomPins.enabled)
		{
			for (const auto& pin : s_customPins)
			{
				const float dx = pin.location.X - playerLoc.X, dy = pin.location.Y - playerLoc.Y;
				const float distSq = dx * dx + dy * dy;
				const float alpha = DistAlpha(sqrtf(distSq), cfgCustomPins.distance);
				if (alpha <= 0.0f) continue;
				const SDK::FLinearColor col = {
					pin.color.R, pin.color.G, pin.color.B,
					pin.color.A > 0.0f ? pin.color.A : 1.0f
				};
				const wchar_t* lbl = pin.playerName.empty() ? L"Pin" : pin.playerName.c_str();
				PushLabel(distSq, ToScreenX(pin.location), s_tex.customPin.Get(), lbl, col, alpha);
			}
		}

		// Sort furthest-first so closest entities paint on top.
		std::sort(drawQueue.begin(), drawQueue.end(),
		          [](const DrawCall& a, const DrawCall& b) { return a.distSq > b.distSq; });

		for (const auto& dc : drawQueue)
		{
			if (dc.kind == DrawKind::IconWithLabel)
				DrawEntityIconWithLabel(dc.screenX, dc.tex, dc.label, dc.colour, dc.alpha);
			else
				DrawEntityIcon(dc.screenX, dc.tex, dc.label, dc.colour, dc.alpha);
		}

		// --- Enemy dots (drawn on the compass line itself, on top of everything else) ---
		// Two-pass per dot: outer glow rect then bright core rect.
		if (cfgEnemies.enabled)
		{
			const float dotCore = 3.0f * scale;
			const float dotGlow = dotCore * 2.5f;
			const float halfCore = dotCore * 0.5f;
			const float halfGlow = dotGlow * 0.5f;

			for (const auto& e : s_enemies)
			{
				const float dx = e.location.X - playerLoc.X, dy = e.location.Y - playerLoc.Y;
				const float dist = sqrtf(dx * dx + dy * dy);
				const float alpha = DistAlpha(dist, cfgEnemies.distance);
				if (alpha <= 0.0f) continue;

				const float sx = ToScreenX(e.location);
				if (!InBounds(sx)) continue;

				const float edgeAlpha = EdgeAlpha(sx);
				const float finalAlpha = alpha * edgeAlpha;
				if (finalAlpha <= 0.0f) continue;

				// Glow halo
				SDK::FLinearColor glow{colEnemy.R, colEnemy.G, colEnemy.B, 0.25f * finalAlpha};
				hud->DrawRect(glow, sx - halfGlow, posY - halfGlow, dotGlow, dotGlow);

				// Bright core
				SDK::FLinearColor core{colEnemy.R, colEnemy.G, colEnemy.B, finalAlpha};
				hud->DrawRect(core, sx - halfCore, posY - halfCore, dotCore, dotCore);
			}
		}
	}

	// ---------------------------------------------------------------------------
	// World end play callback — clears all stale state before the world tears down.
	// Prevents crashes on save reload when the new UWorld reuses the same address.
	// ---------------------------------------------------------------------------

	// ---------------------------------------------------------------------------
	// Draw guard. Right after a load, a world begin or a viewport resize, the game
	// viewport's render target can still be without its RHI texture. A canvas that
	// already holds our items is then flushed into it on the render thread, which
	// asserts ("Texture", RenderTargetPool.cpp). The RHI texture belongs to the
	// render thread and is not reachable from here, so the guard checks what the
	// game thread can see (the viewport exists, has a size, matches the canvas and
	// holds it steady), then waits a few frames for the render thread to catch up.
	// kDrawSettleFrames: the first post-load frame is the one that crashed, and
	// the render target is rebuilt within a frame or two, so 30 frames (0.5 s at
	// 60 fps) leaves a wide margin and costs nothing visible.
	// ---------------------------------------------------------------------------
	static constexpr int kDrawSettleFrames = 30;
	static std::atomic<int> s_drawSettle{ kDrawSettleFrames };
	static bool s_drawSuppressed = false;
	static int s_lastViewportX = 0;
	static int s_lastViewportY = 0;

	static void RestartDrawSettle()
	{
		s_drawSettle.store(kDrawSettleFrames);
	}

	// True when it is safe to put items on the HUD canvas this frame.
	static bool ViewportReadyToDraw(SDK::APlayerController* pc, SDK::UCanvas* canvas)
	{
		int32_t vpX = 0, vpY = 0;
		if (pc) pc->GetViewportSize(&vpX, &vpY);

		const bool sized = vpX > 0 && vpY > 0
			&& vpX == static_cast<int32_t>(canvas->SizeX)
			&& vpY == static_cast<int32_t>(canvas->SizeY);
		if (!sized || vpX != s_lastViewportX || vpY != s_lastViewportY)
			RestartDrawSettle();
		s_lastViewportX = vpX;
		s_lastViewportY = vpY;

		int left = s_drawSettle.load();
		if (left > 0 || !sized)
		{
			if (left > 0) s_drawSettle.compare_exchange_strong(left, left - 1);
			if (!s_drawSuppressed)
			{
				s_drawSuppressed = true;
				LOG_INFO("[Compass] Viewport not ready (viewport=%dx%d canvas=%dx%d) -- not drawing until it settles",
				         vpX, vpY, static_cast<int>(canvas->SizeX), static_cast<int>(canvas->SizeY));
			}
			return false;
		}
		if (s_drawSuppressed)
		{
			s_drawSuppressed = false;
			LOG_INFO("[Compass] Viewport ready -- drawing resumed");
		}
		return true;
	}

	// ---------------------------------------------------------------------------
	// OnExperienceLoadComplete -- fires when the gameplay experience finishes
	// loading (game framework fully ready).  Safe game-thread context for calling
	// StaticLoadObject without touching the streaming system mid-render.
	// ---------------------------------------------------------------------------
	static void OnExperienceLoadComplete()
	{
		RestartDrawSettle();
		LOG_INFO("[Compass] OnExperienceLoadComplete: loading textures");
		LoadAllTextures(true);
	}

	// ---------------------------------------------------------------------------
	// OnAnyWorldBeginPlay -- secondary trigger so textures are re-loaded if the
	// experience callback was missed (e.g. plugin loaded mid-session) or after a
	// seamless travel that fires BeginPlay without re-firing ExperienceLoadComplete.
	// ---------------------------------------------------------------------------
	static void OnAnyWorldBeginPlay(SDK::UWorld* world, const char* worldName)
	{
		if (!world) return;
		s_isChimeraMain = std::string(worldName) == "ChimeraMain";
		if (!s_isChimeraMain) return;
		RestartDrawSettle();

		LOG_INFO("[Compass] OnAnyWorldBeginPlay: '%s' -- loading textures", worldName);
		s_texRetries = 0;
		s_texRetryAccum = 0.0f;
		LoadAllTextures(true);
	}

	// Hot-load seed: the plugin installed after ChimeraMain began, so
	// OnAnyWorldBeginPlay will never fire for this world. The loader calls this on
	// the first tick after we register if ChimeraMain is already running.
	static void OnUIStateChanged(uint64_t /*oldState*/, uint64_t newState, void* /*userData*/)
	{
		if (!(newState & PLUGIN_UI_IN_GAMEPLAY) || s_isChimeraMain) return;

		try
		{
			SDK::UWorld* currentWorld = PluginSdkRuntime::GetWorld();
			if (!currentWorld) return;

			s_isChimeraMain = true;
			LoadAllTextures(true);
			LOG_INFO("[Compass] Install: already in ChimeraMain -- s_isChimeraMain set");
		}
		catch (...) {}
	}

	static void OnMapStateChanged(uint64_t /*oldState*/, uint64_t newState, void* /*userData*/)
	{
		s_mapOpen = (newState & PLUGIN_UI_MAP) != 0;
	}

	static void OnBeforeWorldEndPlay(SDK::UWorld* world, const char* worldName)
	{
		LOG_INFO("[Compass] OnBeforeWorldEndPlay: '%s' — clearing all caches and stale pointers", worldName);

		// The entity caches and the subsystem pointer go with the world, so neither
		// is used on the next one, and the scans fire immediately there.
		ClearEntityCaches();
		s_setMapMenuOpen = false;

		// Taken back while the controller may still reach the server. Either way
		// the next world starts with nothing asked for.
		if (s_isChimeraMain)
			ReleaseServerMapData(world);
		s_serverMapOpenSent = false;
		s_serverMapResendAccum = kServerMapResendSeconds;

		// The texture references persist across worlds; nothing to clear for them.
		// The next world writes its own "N/9 loaded" line.
		s_summaryPending = true;
		RestartDrawSettle();

		// Reset world tracking.
		s_isChimeraMain = false;

		// Notify layout scanners to force reset their internal statics on next call,
		// even if the new world reuses the same pointer address as this one.
		Layout::NotifyWorldEndPlay();

		LOG_INFO("[Compass] OnBeforeWorldEndPlay: cleanup complete");
	}

	// RefreshConfig() re-reads every category into s_cfg (General.TextOnly, Compass.*,
	// Players.*, BaseCores.*, Markers.*, Foundables.*, Enemies.*, CustomPins.*), so any
	// changed item -- regardless of which category it lives in -- needs a refresh.
	// This runs synchronously on the game thread, same as OnHUDPostRender, so the
	// updated value is already in s_cfg by the time the next frame is drawn -- no
	// extra signaling needed for the compass to look live while editing.
	static void OnConfigChanged(const char* category, const char* key, const char* newValue)
	{
		//LOG_INFO("[Compass] Config changed: %s.%s = %s -- refreshing", category, key, newValue);
		RefreshConfig();
	}

	// ---------------------------------------------------------------------------
	// UGameViewportClient::Draw detour + PostRender draw
	// ---------------------------------------------------------------------------

	// Draws the compass during AHUD::PostRender while the canvas is live.
	// This is the correct insertion point for FSR3 Frame Generation: PostRender fires
	// inside UGameViewportClient::Draw, before FSR3 FG captures the UI layer for
	// composition onto generated frames. Drawing here means the compass is included in
	// that UI capture and appears on every display frame (both real and interpolated).
	static void OnHUDPostRender(void* hudPtr)
	{
		if (!CompassConfig::Config::IsEnabled()) return;
		if (!CompassFields::WholeCompass.On()) return;
		if (!s_isChimeraMain) return;

		SDK::AHUD* hud = static_cast<SDK::AHUD*>(hudPtr);
		if (!hud || !hud->Canvas) return;
		if (!ViewportReadyToDraw(hud->GetOwningPlayerController(), hud->Canvas)) return;

		SDK::UWorld* world = nullptr;
		try { world = PluginSdkRuntime::GetWorld(); }
		catch (...) { return; }
		if (!world) return;

		try { DrawCompass(hud, hud->Canvas, world); }
		catch (...) { LOG_ERROR("[Compass] Exception in DrawCompass (PostRender) -- suppressed"); }
	}

	// The viewport detour is kept so we retain the AOB hook infrastructure, but
	// all drawing now happens in OnHUDPostRender above. The detour simply calls
	// through to the original.
	static void __fastcall ViewportDrawDetour(void* thisPtr, void* inViewport, void* sceneCanvas)
	{
		if (g_originalViewportDraw)
			g_originalViewportDraw(thisPtr, inViewport, sceneCanvas);
	}

	// ---------------------------------------------------------------------------
	// Install / Remove
	// ---------------------------------------------------------------------------

	void ResolvePatterns(IPluginSelf* self, IPluginHookScanner* scanner)
	{
		if (!self || !scanner)
			return;

		// Optional: a miss leaves the plugin loaded but silent, which is what the
		// old scan-at-init path did. The loader still lists it for the user.
		//
		// FUNCTION_START on both: Draw is detoured and GatherPlayersData is
		// called, and either way the address has to be a function's primary
		// entry. The loader checks that against the exception directory.
		//
		// Both are keys in the loader's version map. The patterns are compiled
		// in only for the builds that read this plugin's keys, so a shipped build
		// never scans with them.
		g_viewportDrawAddr = PluginMap::Function(scanner, self,
			"UGameViewportClient::Draw", PLUGIN_MAP_PATTERN(AobPatterns::UGameViewportClient_Draw),
			PLUGIN_SCAN_FUNCTION_START, PLUGIN_SCAN_FLAG_OPTIONAL);

		// GatherPlayersData is a map key too. Its prologue is shared with at least
		// one unrelated function on some builds: see aob_patterns.h.
		g_gatherPlayersDataAddr = PluginMap::Function(scanner, self,
			"UCrMapManuSubsystem::GatherPlayersData",
			PLUGIN_MAP_PATTERN(AobPatterns::UCrMapManuSubsystem_GatherPlayersData),
			PLUGIN_SCAN_FUNCTION_START, PLUGIN_SCAN_FLAG_OPTIONAL);

		// ModLoader v1.27.0 is the first release with these built in for game
		// builds 127004 to 130045. A later build needs a version map that has it.
		if (!g_viewportDrawAddr)
			LOG_WARN("[Compass] The compass is off: this game build needs ModLoader v1.27.0 or newer, "
				"or a version object map that covers it");
		else if (!g_gatherPlayersDataAddr || CompassFields::MapMenuOpen.offset < 0)
			LOG_WARN("[Compass] Some map markers are off: this game build needs ModLoader v1.27.0 or newer, "
				"or a version object map that covers it");

		// The engine's strong reference pair that keeps the icon textures alive.
		// Both are global keys in the loader's map and have no pattern of our own.
		// Without an AddRef row the icons are off and the compass draws text markers;
		// without a ReleaseRef row the references are held until the process exits.
		// Each is declared as a feature, so that miss does not refuse the plugin.
		g_addRefAddr = PluginMap::Function(scanner, self,
			"UObject::AddRef", nullptr,
			PLUGIN_SCAN_FUNCTION_START, PLUGIN_SCAN_FLAG_OPTIONAL);
		g_releaseRefAddr = PluginMap::Function(scanner, self,
			"UObject::ReleaseRef", nullptr,
			PLUGIN_SCAN_FUNCTION_START, PLUGIN_SCAN_FLAG_OPTIONAL);
	}

	bool Install(IPluginSelf* self)
	{
		if (!self)
		{
			LOG_ERROR("[Compass] Install called with null self");
			return false;
		}

		IPluginHooks* hooks = self->hooks;

		if (!hooks)
		{
			LOG_ERROR("[Compass] Install called with null hooks interface");
			return false;
		}

		if (!hooks->HUD)
		{
			LOG_ERROR("[Compass] hooks->HUD is null -- compass requires a client build");
			return false;
		}

		g_self  = self;
		g_hooks = hooks;

		SetStrongRefFunctions(g_addRefAddr, g_releaseRefAddr);

		// GatherPlayersData was resolved by its own key back in OnPluginLoadHooks,
		// not taken from the modloader's cache -- see aob_patterns.h for why.
		if (g_gatherPlayersDataAddr)
		{
			g_gatherPlayersDataFn = reinterpret_cast<GatherPlayersData_t>(g_gatherPlayersDataAddr);
			LOG_INFO("[Compass] GatherPlayersData at 0x%llX", static_cast<unsigned long long>(g_gatherPlayersDataAddr));
		}
		else
		{
			LOG_WARN("[Compass] GatherPlayersData address not available -- player markers may not update in real time");
		}

		// Install the UGameViewportClient::Draw detour on the address resolved
		// back in OnPluginLoadHooks.
		uintptr_t addr = g_viewportDrawAddr;
		if (!addr)
		{
			LOG_ERROR("[Compass] UGameViewportClient::Draw unresolved -- compass will not render");
			return false;
		}

		g_viewportDrawHook = hooks->Hooks->Install(addr, (void*)ViewportDrawDetour, (void**)&g_originalViewportDraw);
		if (!g_viewportDrawHook)
		{
			LOG_ERROR("[Compass] Failed to install UGameViewportClient::Draw hook -- compass will not render");
			g_originalViewportDraw = nullptr;
			return false;
		}

		LOG_INFO("[Compass] UGameViewportClient::Draw hook installed at 0x%llX", static_cast<unsigned long long>(addr));

		// PostRender is where we draw the compass -- inside Draw, before FSR3 FG captures the UI layer.
		hooks->HUD->RegisterOnPostRender(OnHUDPostRender);

		// Engine tick drives all entity scanning off the render path.
		hooks->Engine->RegisterOnTick(OnTick);

		// Load textures when the gameplay experience is fully ready.
		hooks->World->RegisterOnExperienceLoadComplete(OnExperienceLoadComplete);

		// Secondary trigger: catches seamless travel and plugin-loaded-mid-session cases.
		hooks->World->RegisterOnAnyWorldBeginPlay(OnAnyWorldBeginPlay);

		hooks->UI->RegisterOnConfigChanged(self, OnConfigChanged);

		// Hot-load seed: if we're already in ChimeraMain when the plugin installs,
		// OnUIStateChanged sets the flag on the loader's next tick.
		if (hooks->GameMenu)
		{
			hooks->GameMenu->RegisterOnUIStateChanged(PLUGIN_UI_IN_GAMEPLAY, OnUIStateChanged, nullptr);
			hooks->GameMenu->RegisterOnUIStateChanged(PLUGIN_UI_MAP, OnMapStateChanged, nullptr);
		}

		// Clear stale state before world teardown.
		hooks->World->RegisterOnBeforeWorldEndPlay(OnBeforeWorldEndPlay);

		// Populate s_cfg immediately so DrawCompass has valid values before
		// OnConfigChanged ever fires (it only fires on subsequent changes).
		RefreshConfig();

		return true;
	}

	void Remove(IPluginHooks* hooks)
	{
		if (g_viewportDrawHook && hooks && hooks->Hooks)
		{
			hooks->Hooks->Remove(g_viewportDrawHook);
			g_viewportDrawHook     = nullptr;
			g_originalViewportDraw = nullptr;
			LOG_INFO("[Compass] UGameViewportClient::Draw hook uninstalled");
		}

		if (g_hooks && g_hooks->HUD)
			g_hooks->HUD->UnregisterOnPostRender(OnHUDPostRender);

		if (g_hooks && g_hooks->Engine)
			g_hooks->Engine->UnregisterOnTick(OnTick);

		if (g_hooks && g_hooks->World)
		{
			g_hooks->World->UnregisterOnExperienceLoadComplete(OnExperienceLoadComplete);
			g_hooks->World->UnregisterOnAnyWorldBeginPlay(OnAnyWorldBeginPlay);
			g_hooks->World->UnregisterOnBeforeWorldEndPlay(OnBeforeWorldEndPlay);
			LOG_INFO("[Compass] World callbacks unregistered");
		}

		if (g_hooks && g_hooks->GameMenu)
		{
			g_hooks->GameMenu->UnregisterOnUIStateChanged(OnUIStateChanged, nullptr);
			g_hooks->GameMenu->UnregisterOnUIStateChanged(OnMapStateChanged, nullptr);
		}

		// Put the game back and give the texture references back, on the game
		// thread only. Shutdown also runs at process exit, off it, where both are
		// left alone.
		const bool onGameThread = hooks && hooks->Engine && hooks->Engine->IsGameThread
			&& hooks->Engine->IsGameThread();
		SDK::UWorld* world = nullptr;
		if (onGameThread && GameplayWorld(world))
		{
			ReleaseServerMapData(world);
			ReleaseMapData(world);
		}
		ReleaseTextures(onGameThread);

		g_hooks        = nullptr;
		g_self         = nullptr;
		g_gatherPlayersDataFn = nullptr;
		g_mapOpenRpcFn.Reset();
	}
}
