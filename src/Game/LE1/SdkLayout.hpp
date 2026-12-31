#pragma once
// Mass Effect LE (ME1): every engine offset, bitmask and UFunction parameter layout the mod uses, in one place
// (v0.16.0, ME1/ME2 port step 2: the subset the shared code needs; the game layer adds its own as it grows).
//
// Source of truth: extern/LExSDK/LE1 (TheFeckless generator, MELE fork) for MassEffect1.exe 2.0.0.48602.
// NEVER copy a value from LE3's SdkLayout.hpp: offsets, masks and parameter structs differ between the games
// (docs/PORT_LE1_LE2.md). Every value below was read from the LE1 headers on 2026-10-17. Confirmed in game by Stage 1
// run 1 (2026-10-17, TESTING.md): the RVAs, vtable[74], iNative 0xDC, Actor/Pawn/Controller/WorldInfo reads,
// m_playerSquad (a BioSquadPlayer) + Members (stride 0x74), m_oBehavior health events, BioWorldInfo.CurrentGame,
// bPlayersOnly 0x790 & 0x80, m_bPausedByFocusLoss 0xC88 & 0x20000, game modes 0 and 7. The rest is still SDK-only.
//
// Parameter structs follow the SDK's #pragma pack(4), like LE3's, with static_asserts on the offsets used.

#include <cstddef>
#include <cstdint>

namespace ME3Coop {
namespace Sdk {

// --- Global RVAs (extern/LExSDK/LE1/SdkInitializer.h: LEx_OBJOBJECTS, LEx_NAME_POOLS) -------------------------
constexpr uintptr_t RVA_GNames   = 0x16A2090;
constexpr uintptr_t RVA_GObjects = 0x1770670;
constexpr int VTable_ProcessEvent = 74;            // Core_classes.h UObject::ProcessEvent (0x250) / 8

// --- Core.Object / Field / Function (Core_classes.h) ---------------------------------------------------------
constexpr size_t Object_Index           = 0x0008;  // int ObjectInternalInteger: this object's slot in GObjects (v0.18.0, SDK LE1 Core_classes.h)
constexpr size_t Object_ObjectFlags     = 0x000C;  // FQWord
static_assert(Object_Index + 4 == Object_ObjectFlags, "ObjectInternalInteger sits right before ObjectFlags");
constexpr size_t Object_Outer           = 0x0040;
constexpr size_t Object_Name            = 0x0048;
constexpr size_t Object_Class           = 0x0050;
constexpr size_t Object_ObjectArchetype = 0x0058;
constexpr size_t Field_SuperField       = 0x0060;  // UField.SuperField (NOT AUTO-GENERATED)
constexpr size_t Function_FunctionFlags = 0x00D8;  // UFunction (NOT AUTO-GEN; LE3 0xE0)
constexpr size_t Function_iNative       = 0x00DC;  // short (LE3 0xE4)
constexpr uint64_t RF_PendingKill       = 0x0000000020000000ull;  // UE3 UnObjBas.h (same engine)

// --- Engine.Actor / Pawn / Controller / PlayerController / Camera / WorldInfo (Engine_classes.h) --------------
constexpr size_t Actor_Location     = 0x0108;      // AActor
constexpr size_t Actor_Rotation     = 0x0114;
constexpr size_t Actor_Velocity     = 0x0138;
constexpr size_t Actor_WorldInfo    = 0x01AC;
constexpr size_t Actor_Tag          = 0x01B4;      // FName (LE3 0x1A0)
constexpr size_t Pawn_Controller    = 0x0400;      // APawn (LE3 0x374)
constexpr size_t Pawn_NextPawn      = 0x0408;
constexpr size_t Pawn_InvManager    = 0x04A0;
constexpr size_t Pawn_Weapon        = 0x04A8;
// v0.21.194: the squad AI behind a copy's BioAI_Inactive (SFXGame_classes.h LE1)
constexpr size_t AiController_OldController = 0x0564;   // ABioAiController* OldController (ChangeAI's cached controller)
constexpr size_t AiController_MyBP = 0x054C;            // ABioPawn* MyBP (set by Possess, cleared by UnPossess; SFXGame.txt #4061/#4062)
constexpr size_t SquadPlayer_TickTimer = 0x0608;        // float m_fSquadTickTimer (ABioSquadPlayer, SFXStrategicAI_classes.h LE1; v0.21.196)
constexpr size_t Henchman_TickTimer = 0x064C;           // float m_fTickTimer (ABioAI_Henchman; its Tick's squad part runs at 2 s)
constexpr size_t Controller_Pawn    = 0x03DC;      // AController (LE3 0x3BC)
constexpr size_t PC_PlayerCamera    = 0x06B0;      // APlayerController
constexpr size_t Camera_CameraCachePOV = 0x045C;   // ACamera.CameraCache (FTCameraCache: POV at +0, Engine_structs.h)
constexpr size_t WorldInfo_PawnList = 0x069C;      // AWorldInfo
constexpr size_t InvManager_InventoryChain = 0x0294;   // AInventoryManager
constexpr size_t Inventory_Next     = 0x02BC;      // AInventory.Inventory (linked list)

// --- SFXGame.BioPlayerController / SFXGameModeManager (SFXGame_classes.h) ------------------------------------
constexpr size_t BioPC_GameModeManager = 0x0A70;   // USFXGameModeManager* (LE1 names it GameModeManager)
constexpr size_t BioPlayerInput_bWantsToZoom = 0x0368;   // v0.21.14 (D7): byte bWantsToZoom (UBioPlayerInput, SFXGame_classes.h LE1; the aim key)
constexpr size_t PlayerController_PlayerInput = 0x0708;   // UPlayerInput* PlayerInput (APlayerController, Engine_classes.h LE1; v0.20.96: BioPlayerInput.IsCombatEnabled)
constexpr size_t GameModeManager_GameModes = 0x0070;
constexpr size_t GameModeManager_CurrentMode = 0x00B8;   // EGameModes (LE1 numbering, PORT_LE1_LE2.md: 0 Default,
                                                         // 1 Vehicle, 2 PowerWheel, 3 WeaponWheel, 4 Command,
                                                         // 5 Conversation, 6 Cinematic, 7 GUI, 8 Movie, 9 Galaxy,
                                                         // 10 Minigame, 11 Photo, 12 FlyCam; unverified)

// --- ME1 Stage 1 probes (v0.16.4; Engine_classes.h / SFXGame_classes.h / SFXGame_structs.h, LE1) ------------------
constexpr size_t WorldInfo_StreamingLevels = 0x03F8;   // TArray<ULevelStreaming*>
constexpr size_t WorldInfo_Pauser   = 0x0644;          // APlayerReplicationInfo*
constexpr size_t WorldInfo_Flags790 = 0x0790;
constexpr uint32_t WorldInfo_bPlayersOnly        = 0x00000080;   // LE3: 0x400 at 0x7C0
constexpr uint32_t WorldInfo_bPlayersOnlyPending = 0x00000100;
constexpr size_t CoverLink_Slots = 0x0384;             // TArray<FCoverSlot> (ACoverLink, SDK LE1 Engine_classes.h; v0.20.137)
constexpr size_t Vehicle_Driver = 0x0680;              // APawn* Driver (AVehicle, SDK LE1 Engine_classes.h; v0.20.136)
constexpr size_t ZoneInfo_KillZ = 0x028C;             // float (AZoneInfo, WorldInfo's base; SDK LE1 Engine_classes.h): below it Pawn.FellOutOfWorld
constexpr size_t WorldInfo_TimeSeconds = 0x0720;       // float
constexpr size_t WorldInfo_RealTimeSeconds = 0x0728;   // float
constexpr size_t WorldInfo_GRI = 0x067C;               // AGameReplicationInfo* (transient: each world makes its own; v0.19.5 K1)
static_assert(WorldInfo_RealTimeSeconds == 0x0728 && WorldInfo_GRI == 0x067C, "SDK LE1 AWorldInfo");
constexpr size_t LevelStreaming_PackageName = 0x0098;  // FName
constexpr size_t LevelStreaming_LoadedLevel = 0x00A0;  // ULevel*
constexpr size_t LevelStreaming_Flags       = 0x00CC;
constexpr uint32_t LevelStreaming_bIsVisible             = 0x00000001;
constexpr uint32_t LevelStreaming_bHasLoadRequestPending = 0x00000008;   // LE3 0x4, LE2 0x20
constexpr uint32_t LevelStreaming_bShouldBeLoaded        = 0x00000200;
constexpr uint32_t LevelStreaming_bShouldBeVisible       = 0x00000400;
constexpr size_t BioWorldInfo_PlayerSquad = 0x0ADC;         // ABioPlayerSquad* m_playerSquad
constexpr size_t BioWorldInfo_CurrentGame = 0x0AE4;         // UBioSaveGame* (ME1's save/load object)
constexpr size_t BioSaveGame_CharacterID = 0x00E8;          // v0.21.182: FString m_sCharacterID (the career folder; SDK LE1 SFXGame_classes.h UBioSaveGame)
static_assert(BioSaveGame_CharacterID == 0xE8, "LE1 UBioSaveGame.m_sCharacterID");
constexpr size_t BioSaveGame_Flags = 0x0290;              // v0.21.402: the bitfield that holds m_bLastSaveSuccess (SDK LE1 SFXGame_classes.h)
constexpr uint32_t BioSaveGame_LastSaveSuccess = 0x00000800;
constexpr size_t BioGamerProfile_LastSaveGame = 0x0140;     // v0.21.203: FString m_sLastSaveGame (SDK LE1 SFXGame_classes.h UBioGamerProfile; read at exe 0xadb5dd)
static_assert(BioGamerProfile_LastSaveGame == 0x140, "LE1 UBioGamerProfile.m_sLastSaveGame");
constexpr size_t BioWorldInfo_GlobalVariables = 0x0AFC;     // UBioGlobalVariableTable*
constexpr size_t BioWorldInfo_CurrentConversation = 0x0B1C; // UBioConversation* m_oCurrentConversation
constexpr size_t BioWorldInfo_FlagsC88 = 0x0C88;
constexpr size_t Actor_BioComponent = 0x0204;          // v0.21.259: AActor.oBioComponent (UBioBaseComponent*, SDK LE1 Engine_classes.h AActor 0x0204)
constexpr size_t ActorBehavior_DeadFlags = 0x0274;     // v0.21.259: UBioActorBehavior m_bIsDead (SDK LE1 SFXGame_classes.h 0x0274 [0x00000040])
constexpr uint32_t ActorBehavior_bIsDead = 0x00000040;
static_assert(Actor_BioComponent == 0x0204 && ActorBehavior_DeadFlags == 0x0274, "LE1 oBioComponent / m_bIsDead (SDK)");
constexpr uint32_t BioWorldInfo_bTriggeredGameOver = 0x04000000;   // v0.21.251: in FlagsC88 (SDK LE1 SFXGame_classes.h ABioWorldInfo 0x0C88 [0x04000000])
// v0.20.75 (census C, me2-code's N1 8c09c7f): SFXGame_classes.h LE1 ABioWorldInfo m_WorldStreamingStates 0x848
// (TArray<FWorldStreamingState> 0xC each: FName Name 0x0, Enabled bit 0 of the dword at 0x8) and ABioTriggerStream StreamingStates
// 0x2C4 (TArray<FBioStreamingState> 0x30 each, FName StateName 0x20); SFXGame_structs.h LE1. ME1 has no BioWorldInfo.SetStreamingState.
constexpr size_t BioWorldInfo_WorldStreamingStates = 0x0848;
constexpr size_t WorldStreamingState_Name  = 0x0000;
constexpr size_t WorldStreamingState_Flags = 0x0008;
constexpr size_t WorldStreamingState_Size  = 0x000C;
constexpr size_t BioTriggerStream_StreamingStates = 0x02C4;
constexpr size_t BioStreamingState_StateName = 0x0020;
constexpr size_t BioStreamingState_Size      = 0x0030;
static_assert(BioWorldInfo_WorldStreamingStates == 0x848 && BioTriggerStream_StreamingStates == 0x2C4 && BioStreamingState_Size == 0x30,
              "SDK LE1 BioWorldInfo / BioTriggerStream streaming states");
constexpr uint32_t BioWorldInfo_bPausedByFocusLoss = 0x00020000;
constexpr size_t BioActorBehavior_ActorType = 0x018C;       // UBioActorType* m_oActorType (UBioActorBehavior): Actor.Spawn's pActorType (v0.19.1)
constexpr size_t BioActorBehavior_AppearanceType = 0x01CC;  // v0.21.311: UBioInterface_Appearance* m_oAppearanceType (LExSDK LE1 SFXGame_classes.h)
constexpr size_t Appearance_MorphFace = 0x0070;             // v0.21.311: UBioMorphFace* m_oMorphFace (UBioInterface_Appearance): a custom head
static_assert(BioActorBehavior_AppearanceType == BioActorBehavior_ActorType + 0x40 && Appearance_MorphFace == 0x70, "SDK LE1 m_oAppearanceType / m_oMorphFace");
constexpr size_t BioPawn_Behavior = 0x07D4;                 // UBioPawnBehavior* m_oBehavior (health, powers, squad live here in ME1)
constexpr size_t BioBaseSquad_Members = 0x0314;             // TArray<FMemberData>
constexpr size_t BioBaseSquad_SquadFaction = 0x0384;         // UClass* SquadFaction (ABioBaseSquad; v0.20.67: a stand-in's side)
constexpr size_t EpicBehavior_SquadInterface = 0x0308;       // UBioPawnSquadInterface* m_oSquadInterface (UBioEpicPawnBehavior; v0.20.69)
constexpr size_t MemberData_SquadMember = 0x0048;           // APawn*
constexpr size_t MemberData_Stride = 0x74;                  // BioSquadPlayer.Members (confirmed in game; the SDK says 0x73)
constexpr size_t MemberData_Size = 0x0073;                  // SDK size; the array stride is 0x74 (confirmed in game 2026-10-17)
// v0.20.93 (probe commandmenu, ME1 QA's 001021): a member's tactical order (LExSDK LE1 SFXGame_structs.h FMemberData;
// SquadOrderUsePower stores it, ApplyTacticalOrders carries it out). eAction: BioBaseSquad.EBioTacticalAction (0 none, 3 power).
constexpr size_t MemberData_nmPower = 0x0058;               // FName nmPower
constexpr size_t MemberData_OrderedTarget = 0x0060;         // APawn* oOrderedAttackTarget
constexpr size_t MemberData_Flags = 0x006C;                 // bMoveOrderAssigned 0x1, bCurrentlyMoving 0x2, bCoverAssigned 0x4, bActionOrderAssigned 0x8
constexpr uint32_t MemberData_bActionOrderAssigned = 0x00000008;
constexpr size_t MemberData_eAction = 0x0070;               // uint8
static_assert(MemberData_nmPower == 0x58 && MemberData_OrderedTarget == 0x60 && MemberData_Flags == 0x6C && MemberData_eAction == 0x70 &&
              MemberData_eAction < MemberData_Size, "SDK LE1 FMemberData");
// v0.21.316 (003744): FMap_Mirror m_mapPreviousWeps, a native TMap<APawn*, BYTE> the GC doesn't know (LExSDK LE1 UBioConversation 0x60).
// Layout read from exe 0xc85800 / 0x75060: elements 0x14 apart (key 0x0), TArray at 0x0, the allocation bits at 0x10 (4 words inline, a
// heap pointer at 0x20 instead when set, their number at 0x28)
// v0.21.318 (grenades), LExSDK LE1: AActor.LifeSpan, UBioPawnBehavior.SecondaryWeapon, ABioGrenade.m_pItem, ABioGrenadeProjectileFrisbee.m_bIsStuck (bit 0)
constexpr size_t Actor_LifeSpan = 0x0248;
constexpr size_t PawnBehavior_SecondaryWeapon = 0x03B4;
constexpr size_t BioGrenade_Item = 0x03E8;
constexpr size_t GrenadeFrisbee_Flags = 0x0384;
constexpr size_t Actor_DeleteFlags = 0x0270;              // v0.21.317: AActor bDeleteMe [0x00000008]: Destroy sets it at once; the GC frees the actor later (003755: 23 s)
constexpr uint32_t Actor_bDeleteMe = 0x00000008;
constexpr size_t Conversation_PreviousWeps = 0x0060;
constexpr size_t PreviousWeps_Bits = 0x10, PreviousWeps_BitsHeap = 0x20, PreviousWeps_NumBits = 0x28, PreviousWeps_Stride = 0x14;
constexpr size_t Conversation_ReplyIndices = 0x0108;        // TArray<int> (UBioConversation)
constexpr size_t Conversation_ResRefID = 0x0264;
constexpr size_t BioPC_PlayerSelection = 0x0AB8;           // UBioPlayerSelection* m_oPlayerSelection (ABioPlayerController; v0.19.1 R3)
constexpr size_t PlayerSelection_CurrentTarget = 0x0070;   // AActor* m_oCurrentSelectionTarget
// v0.21.288 (probe usetarget, me1-qa's #2): the rest of UBioPlayerSelection (SDK LE1 SFXGame_classes.h; FBioSelection SFXGame_structs.h 0x10)
constexpr size_t PlayerSelection_InRange = 0x0060;         // TArray<FBioSelection> m_lSelectionsInRange
constexpr size_t PlayerSelection_LastTarget = 0x0078;      // AActor* m_oLastSelectionTarget
constexpr size_t PlayerSelection_TimeSinceChange = 0x0084; // float m_fTimeSinceSelectionChanged
constexpr size_t PlayerSelection_Flags = 0x00A4;           // bObstructed 0x1, bIsCombatTarget 0x2, bMagneticLocked 0x4, bOnPlayerSelectionFailed 0x8
constexpr size_t PlayerSelection_Mode = 0x00A8;            // uint8 m_eCurrentSelectionMode
constexpr size_t BioSelection_Size = 0x10;                 // FBioSelection: AActor* m_pTarget 0x0, float m_fAngle 0x8, float m_fRange 0xC
static_assert(PlayerSelection_InRange + 0x10 == PlayerSelection_CurrentTarget && PlayerSelection_LastTarget == 0x78 &&
              PlayerSelection_Flags == 0xA4 && PlayerSelection_Mode == 0xA8, "SDK LE1 UBioPlayerSelection");
constexpr size_t Conversation_Owner    = 0x01DC;           // AActor* m_pConversationOwner (v0.19.1 R3: who the scene is with)
constexpr size_t Conversation_Speaker  = 0x01EC;           // AActor* m_pSpeaker
constexpr size_t Conversation_Listener = 0x01FC;           // AActor* m_pListener
constexpr size_t Conversation_CurrentEntry = 0x0268;
constexpr size_t Conversation_SelectedReply = 0x0270;
// --- ME1 Stage 1 run 2 (v0.16.5; SFXGame_classes.h / Engine_structs.h, LE1) ----------------------------------------
constexpr size_t EpicBehavior_Powers = 0x029C;              // TArray<UBioPower*> m_powers (UBioEpicPawnBehavior)
constexpr size_t Behavior_CurrentTarget = 0x01AC;           // AActor* m_oCurrentTarget (UBioActorBehavior): SquadOrderUsePower's target
// v0.20.87 (the 8 Nov session's +0xbd82a5 crash x7, all inside BioPawn.FadeOutHolsterAnim): the select-weapon modal's switch target.
// LExSDK LE1 SFXGame_classes.h: UBioActorBehavior.m_oCurrentModalActive 0x1A4; UBioActiveSelectWeapon m_oEquipment 0x78,
// m_eWeaponToSwitchTo 0xA8; UBioEquipment m_QuickSlotArray[4] 0x94 (ABioWeapon*), m_eQuickSlotCurrent 0xB8. The native reads
// Cast(m_QuickSlotArray[m_eWeaponToSwitchTo])+0x4C0, so an empty target slot crashes (dump disassembly, +0xbc88b2 -> +0xbd82a5).
constexpr size_t Behavior_CurrentModalActive = 0x01A4;
constexpr size_t ActiveSelectWeapon_Equipment = 0x0078;
constexpr size_t ActiveSelectWeapon_SwitchTo = 0x00A8;
static_assert(Behavior_CurrentModalActive == 0x1A4 && ActiveSelectWeapon_Equipment == 0x78 && ActiveSelectWeapon_SwitchTo == 0xA8,
              "SDK LE1 BioActorBehavior / BioActiveSelectWeapon");   // BioEquipment's quick slots: Equipment_QuickSlots below
// v0.21.125: UBioActiveSelectWeapon m_bHolsterCurrentWeapon : 1 at 0xA4 bit 0x1 (m_bDrawCurrentWeapon 0x2; SFXGame_classes.h)
constexpr size_t ActiveSelectWeapon_Flags = 0x00A4;
constexpr uint32_t ActiveSelectWeapon_bHolsterCurrent = 0x1;
static_assert(ActiveSelectWeapon_Flags == 0xA4, "SDK LE1 BioActiveSelectWeapon m_bHolsterCurrentWeapon");
constexpr size_t Power_nmPower = 0x06C8;                    // FName (UBioPower)
constexpr size_t Power_TotalCooldownTime = 0x0704;          // float
constexpr size_t Power_CooldownRemaining = 0x0708;          // float
constexpr size_t Power_Enabled = 0x070C;                    // int m_nEnabled
constexpr size_t QuasarLayout_Flags = 0x00F8;             // v0.21.26: UBioSeqAct_DUISetQuasarLayout bShow bit (SFXGame_classes.h LE1)
constexpr uint32_t QuasarLayout_bShow = 0x00000001;
constexpr size_t Power_SuppressedCount = 0x0710;           // v0.21.21: int m_nSuppressedCount (UBioPower, SFXGame_classes.h LE1)
constexpr size_t Power_HUDType = 0x071C;                    // v0.21.19: byte m_eHUDType (EBioPowerHUDType, SFXGame.txt #6418)
constexpr uint8_t PowerHUD_NotMappable = 5;                 // BIO_POWER_HUD_TYPE_NOT_MAPPABLE (melee: Rifle_Butt, Pistol_Whip)
// v0.20.6 (Track 3 item 5): UBioPowerScript m_oPower (after m_vWorldImpactLocation 0x60 and m_vWorldImpactNormal 0x6C; the
// script is made by BioActivePower.CreatePowerScript when the cast runs)
constexpr size_t PowerScript_Power = 0x0078;                // UBioPower* m_oPower
// v0.20.9: UBioActivePower (SFXGame_classes.h; the running cast; v0.20.10: found in GObjects by m_oPowerScript, its script's Outer is the caster pawn)
constexpr size_t ActivePower_LocationToAimAt = 0x0090;      // FVector m_vLocationToAimAt
constexpr size_t ActivePower_PowerScript = 0x00A4;          // UBioPowerScript* m_oPowerScript
constexpr size_t ActivePower_TargetToAimAt = 0x00DC;        // AActor* m_oTargetToAimAt
constexpr size_t GlobalVars_BoolVariables = 0x0060;         // TArray<int> bit array (UBioGlobalVariableTable)
constexpr size_t GameModeBase_Bindings = 0x00A8;            // TArray<FKeyBind> (USFXGameModeBase)
constexpr size_t KeyBind_Name = 0x0010;                     // FName (FKeyBind, size 0x1C)
constexpr size_t KeyBind_PackedStride = 0x001C;
constexpr size_t KeyBind_Flags = 0x0018;                    // bits Control 0x1, Shift 0x2, Alt 0x4 (FKeyBind; v0.20.31)
constexpr uint32_t KeyBind_bControl = 0x1, KeyBind_bShift = 0x2, KeyBind_bAlt = 0x4;
constexpr uint8_t DisableType_AI = 0;                       // EDisableType DT_AI (DT_Power 1, DT_Offensive 2)
// --- ME1 Stage 1 run 4 (v0.16.8; Engine_classes.h / SFXGame_classes.h, LE1) -----------------------------------------
constexpr size_t ActorFactory_SpawnPoints = 0x010C;         // TArray<AActor*> (USeqAct_ActorFactory)
constexpr size_t BioPC_CommandTarget = 0x0A88;              // APawn* m_oCommandTarget (BioPlayerController; logged only)
constexpr size_t Behavior_Flags274 = 0x0274;                // UBioActorBehavior
constexpr uint32_t Behavior_bInActionStation = 0x00001000;    // same word (0x274): standing in a BioSeqAct_ActionStation (v0.20.35)
constexpr size_t Behavior_LeaveActionStation = 0x0240;      // int m_nLeaveActionStation (UBioActorBehavior): EBioActionStationExitCondition
                                                            // the station's latent action reads (ProxyTakeDamage sets 2 = combat exit)
constexpr uint32_t Behavior_bTargetable         = 0x00004000;
constexpr uint32_t Behavior_bTargetableOverride = 0x00008000;   // the Mako entry sets both (override TRUE, targetable FALSE)
constexpr uint32_t Behavior_bCombatTargetable         = 0x00010000;   // the solo test mode (SoloLE1); SFXGame_classes.h LE1: 0x0274
constexpr uint32_t Behavior_bCombatTargetableOverride = 0x00020000;
static_assert(Behavior_bTargetableOverride << 2 == Behavior_bCombatTargetableOverride, "m_bTargetable, ..Override, m_bCombatTargetable, ..Override");
constexpr uint32_t Behavior_bMin1HealthOverride = 0x00000010;   // same word (0x274)
constexpr uint32_t Behavior_bMin1Health         = 0x00000020;
constexpr size_t Conversation_DialogMode = 0x0274;          // int m_nDialogMode (UBioConversation)
constexpr size_t Conversation_DelayedReplyChoice = 0x02A8; // int m_nDelayedReplyChoice
constexpr size_t Conversation_Flags2C0 = 0x02C0;
constexpr uint32_t Conversation_bConversationEnded = 0x00000004;
constexpr uint32_t Conversation_bAmbient = 0x00000200;      // m_bAmbient (Flags2C0, CPF_Transient; v0.19.8 E3.4)
// v0.21.295 (me1-qa 003588: a client's late copy of 891 ended 0.1 s after it started, with no pick): Flags2C0's other end bits and
// the conversation's player (SFXGame_classes.h LE1 UBioConversation: m_pConversationPlayer 0x1E4; m_bSkipRequested 0x20,
// m_bFailed 0x1000, m_bInterrupted 0x2000, m_bKismetInitiated 0x4000, m_bConversationOver 0x8000)
constexpr size_t Conversation_Player = 0x01E4;
constexpr uint32_t Conversation_bSkipRequested = 0x00000020, Conversation_bFailed = 0x00001000, Conversation_bInterrupted = 0x00002000,
                   Conversation_bKismetInitiated = 0x00004000, Conversation_bConversationOver = 0x00008000;
static_assert(Conversation_Player == 0x01E4 && Conversation_bFailed == 0x1000 && Conversation_bInterrupted == 0x2000, "SDK LE1 BioConversation end bits");
// v0.21.296 (me1-qa 003594): the op that started a Kismet talk (UBioConversation m_pKismetStart 0x204, SFXGame_classes.h LE1;
// the op's natives at exe +0xc8bcf0/+0xc8d770 compare it before they interrupt the talk)
constexpr size_t Conversation_KismetStart = 0x0204;
static_assert(Conversation_KismetStart == Conversation_Listener + 8, "SDK LE1 BioConversation m_pKismetStart");
// v0.21.299 (me1-qa 003605: a late copy answered each unknown wheel with reply 0 and looped 11 -> 12 -> 14 -> 11 for 3 minutes): the
// conversation's node graph, to find the reply toward the host's entry (SFXGame_classes.h LE1 UBioConversation m_EntryList 0xB8,
// m_ReplyList 0xC8; SFXGame_structs.h FBioDialogEntryNode 0x6C with ReplyListNew 0x40, FBioDialogReplyListDetails 0x19 with nIndex
// 0x10, FBioDialogReplyNode 0x59 with EntryList 0x40). Array strides are the sizes rounded to 4 (ME3's 0x6C/0x1C read its wheels);
// PortTalk checks each candidate stride against the whole graph before it uses one.
constexpr size_t Conversation_EntryList = 0x00B8, Conversation_ReplyList = 0x00C8;
constexpr size_t EntryNode_Stride = 0x006C, EntryNode_ReplyListNew = 0x0040;
// v0.21.301: TArray<int> m_StartingList 0xA8 (UBioConversation) and FBioDialogNode's condition (SFXGame_structs.h LE1)
constexpr size_t Conversation_StartingList = 0x00A8;
constexpr size_t DialogNode_ConditionalFunc = 0x001C, DialogNode_ConditionalParam = 0x0020, DialogNode_Flags = 0x0038;
constexpr uint32_t DialogNode_bFireConditional = 0x00000001;
static_assert(Conversation_StartingList + 0x10 == Conversation_EntryList && DialogNode_ConditionalParam == DialogNode_ConditionalFunc + 4 &&
              DialogNode_Flags < EntryNode_ReplyListNew, "SDK LE1 BioConversation starting list");
constexpr size_t ReplyDetails_Stride = 0x001C, ReplyDetails_nIndex = 0x0010;
constexpr size_t ReplyNode_Stride = 0x005C, ReplyNode_EntryList = 0x0040;
static_assert(Conversation_ReplyList == Conversation_EntryList + 0x10 && EntryNode_ReplyListNew == 0x40 && ReplyNode_EntryList == 0x40 &&
              ReplyDetails_Stride >= 0x19 && ReplyNode_Stride >= 0x59 && EntryNode_Stride >= 0x6C, "SDK LE1 BioConversation node graph");
constexpr size_t StartConversation_Conv = 0x0110;           // UBioConversation* Conv (UBioSeqAct_StartConversation)
constexpr size_t ShowMessage_SrText = 0x0110;               // v0.21.143 (H3): int srText (UBioSeqAct_ShowMessage, SFXGame_classes.h LE1)
static_assert(Conversation_Flags2C0 == 0x02C0 && Conversation_bAmbient == 0x200 && StartConversation_Conv == 0x0110, "SDK LE1 BioConversation / StartConversation");
// v0.21.279 (me1-qa 003375): UBioSeqAct_StartConversation bitfield at 0x124 (SFXGame_classes.h LE1: m_bPreLoading 0x80, m_bPlayRequested 0x100)
constexpr size_t StartConversation_Flags124 = 0x0124;
constexpr size_t SeqEventTouch_TouchedList = 0x0148;     // v0.21.281: TArray<AActor*> TouchedList (USeqEvent_Touch, Engine_classes.h LE1)
static_assert(SeqEventTouch_TouchedList == 0x148, "SDK LE1 SeqEvent_Touch.TouchedList");
constexpr size_t SeqEventTouch_Flags = 0x0158;           // v0.21.369: the bitfield after TouchedList (USeqEvent_Touch, Engine_classes.h LE1)
static_assert(SeqEventTouch_Flags == SeqEventTouch_TouchedList + 0x10, "SDK LE1 SeqEvent_Touch flags");
constexpr uint32_t SeqEventTouch_bForceOverlapping = 0x00000001;
constexpr uint32_t StartConversation_bPreLoading = 0x00000080;
constexpr uint32_t StartConversation_bPlayRequested = 0x00000100;
static_assert(StartConversation_Flags124 == 0x124 && StartConversation_bPreLoading == 0x80 && StartConversation_bPlayRequested == 0x100, "SDK LE1 StartConversation flags");
// v0.19.11 (overnight Track 3 item 8, ME3 v0.18.18 N3): UBioSFHandler_BlackScreen (SFXGame_classes.h LE1) has no alpha
// or display mode: m_bFadeInProgress (bit 0 at 0x9C) and m_eFadeMode (BlackScreenFadeModes 0 NoFade, 1 FadeToBlack,
// 2 FadeFromBlack). "Black" here = fade mode 1 (unconfirmed in game). Hide(bWithFade) is a script function with locals.
constexpr size_t BlackScreen_Flags9C = 0x009C;
constexpr uint32_t BlackScreen_bFadeInProgress = 0x00000001;
constexpr size_t BlackScreen_FadeMode = 0x00A0;              // byte m_eFadeMode
static_assert(BlackScreen_Flags9C == 0x009C && BlackScreen_FadeMode == 0x00A0, "SDK LE1 UBioSFHandler_BlackScreen");
// v0.21.151 (me1-qa 001918: the probe's black screen read mode 0 / alpha 0 1.9 s after Show while the screen stayed black): the fade's
// end (HandleEvent command 1, SFXGame.txt #20198) sets m_eFadeMode back to NoFade and leaves the panel up; only the end of a fade FROM
// black removes it (MassEffectGuiManager.RemoveBlackScreen #21560 clears m_oBlackScreenHandler). So the screen is black while the
// GUI manager still holds the handler. UMassEffectGuiManager.m_oBlackScreenHandler (LExSDK LE1 SFXGame_classes.h).
constexpr size_t GuiManager_BlackScreenHandler = 0x0214;
static_assert(GuiManager_BlackScreenHandler == 0x0214, "SDK LE1 UMassEffectGuiManager.m_oBlackScreenHandler");
// v0.19.13 (overnight Track 3 item 4, ME3's MissionIntro hard hold): the squad selection screen. UBioSFHandler (Engine_classes.h
// LE1) oPanel; UBioSFHandler_PartySelection (SFXGame_classes.h LE1; the PC's BioSFHandler_PCPartySelection adds no fields)
// lstMemberInfo, m_nPartyMember1/2; FPartySelectMemberInfo (SFXGame_structs.h LE1, 0x24) Tag / InPartyLabel. The ME1 dump's
// script: HandleEvent(2) stores the pick and opens the confirm box; the box calls FinalizeParty(bAPressed, nContext,
// bYPressed); true sets the InParty plot bools and HidePartySelect()s, false does nothing (the box closes: Cancel).
constexpr size_t SFHandler_Panel = 0x0080;                   // UBioSFPanel*
constexpr size_t PartySelect_MemberInfo = 0x009C;            // TArray<FPartySelectMemberInfo>
constexpr size_t PartySelect_Member1 = 0x00C0;               // int m_nPartyMember1
constexpr size_t PartySelect_Member2 = 0x00C4;               // int m_nPartyMember2
constexpr size_t PartyMemberInfo_Stride = 0x0024;
constexpr size_t PartyMemberInfo_Tag = 0x0000;               // FName
constexpr size_t PartyMemberInfo_InPartyLabel = 0x0018;      // FName (plot bool)
static_assert(SFHandler_Panel == 0x0080 && PartySelect_MemberInfo == 0x009C && PartySelect_Member1 == 0x00C0 &&
              PartySelect_Member2 == 0x00C4 && PartyMemberInfo_Stride == 0x0024 && PartyMemberInfo_InPartyLabel == 0x0018,
              "SDK LE1 UBioSFHandler_PartySelection");
// v0.20.57 (ME1 review O4, 000470: a client saw its own wheel while the host picked): UBioSFHandler_Conversation (SFXGame_classes.h
// LE1) flags at 0x13C: m_bDisplayInvestigateSubMenu 0x1, m_bDisplayingWheel 0x2. Its Update event (Engine BioSFHandler.Update,
// native-called) sets the bit when it fills the wheel (UpdateConversationOptions) and HideWheel()s the panel when it drops it.
constexpr size_t ConvHandler_Flags = 0x013C;
constexpr uint32_t ConvHandler_bDisplayingWheel = 0x00000002;
constexpr uint32_t ConvHandler_bInvestigateSubMenu = 0x00000001;   // v0.20.134: m_bDisplayInvestigateSubMenu
constexpr size_t ConvHandler_ReplyLocations = 0x00AC;         // v0.20.135: int m_aReplyLocations[6] (wheel position -> reply category)
constexpr size_t ConvHandler_InvestigateLocations = 0x00C4;   // v0.20.135: int m_aInvestigateLocations[6]
constexpr int32_t ReplyCategory_Investigate = 5;                   // v0.20.134: EReplyCategory REPLY_CATEGORY_INVESTIGATE (SFXGame_classes.h LE1)
static_assert(ConvHandler_Flags == 0x013C, "SDK LE1 UBioSFHandler_Conversation");
// v0.20.57 (ME1 review O1, stores through the host): UBioSFHandler_Shop (SFXGame_classes.h LE1), UBioInventory's plot items and
// credits, FBioPlotPseudoItem (SFXGame_structs.h LE1, 0x18). The ME1 dump's script: HandleEvent 6 = BuyCurrentItem, 7 = SellCurrentItem.
constexpr size_t Shop_Shop = 0x00CC;                        // ABioShop* m_shop
constexpr size_t Shop_CombinedInventory = 0x00EC;           // UBioInventory* m_combinedShopInventory (what the screen lists to buy)
constexpr size_t Shop_GuiIndex = 0x0154;                    // v0.21.2: int m_currentGUIIndex
constexpr size_t Shop_MasterIndex = 0x0158;                 // int m_currentMasterIndex
constexpr size_t Shop_PlotItemIndex = 0x015C;               // int m_currentPlotItemIndex
constexpr size_t Shop_Flags = 0x016C;                       // m_preInitializationSucceeded 0x1, m_isPlayerBuying 0x2
constexpr uint32_t Shop_bPlayerBuying = 0x00000002;
constexpr size_t Shop_CurrentSlot = 0x0170;                 // uint8 m_currentSlot (GuiEquipSlots: 8 = EQUIP_SLOT_Buyback)
constexpr uint8_t Shop_SlotBuyback = 8;
constexpr size_t Inventory_PlotItems = 0x007C;              // TArray<FBioPlotPseudoItem> m_aPlotItem
constexpr size_t Inventory_MaxCredits = 0x00C8;             // int m_nMaxCredits
constexpr size_t PlotItem_Stride = 0x0018;
constexpr size_t PlotItem_Name = 0x0000;                    // int m_LocalizedName (strref)
constexpr size_t PlotItem_ExportID = 0x0008;                // int m_exportID (the plot transition the purchase runs)
constexpr size_t PlotItem_BasePrice = 0x000C;               // int m_basePrice
static_assert(Shop_Shop == 0xCC && Shop_CombinedInventory == 0xEC && Shop_MasterIndex == 0x158 && Shop_Flags == 0x16C &&
              Shop_CurrentSlot == 0x170 && Inventory_PlotItems == 0x7C && PlotItem_BasePrice == 0x0C,
              "SDK LE1 UBioSFHandler_Shop / UBioInventory");
// v0.20.61 (ME1 review O3, other players' cover): ABioPawn's cover bytes (SFXGame_classes.h LE1). eCoverState is EBioCoverStates
// (0 none, 1 in cover, 2 lean left, 3 lean right, 4 pop-up); CoverType / CoverAction are Engine.CoverLink's ECoverType / ECoverAction.
constexpr size_t BioPawn_CoverState = 0x0A4C;               // uint8 eCoverState
constexpr size_t BioPawn_LeanAnimState = 0x0A4D;            // uint8 eLeanAnimationState
constexpr size_t BioPawn_DesiredLeanState = 0x0A4E;         // uint8 eDesiredLeanAnimationState
constexpr size_t BioPawn_CoverMoveDirection = 0x0A53;       // uint8 CoverMoveDirection
constexpr size_t BioPawn_CoverLeanBias = 0x0A54;            // uint8 CoverLeanBias
constexpr size_t BioPawn_CoverType = 0x0A55;                // uint8 CoverType
constexpr size_t BioPawn_CoverFlags = 0x0A40;               // v0.20.138: bInCover 0x20 (ABioPawn, SDK LE1 SFXGame_classes.h)
constexpr uint32_t BioPawn_bInCover = 0x00000020;
constexpr uint32_t BioPawn_bInPortArms = 0x00000004;   // v0.21.287: same flag word (bPortArmsEnabled 0x1, bCanUsePortArms 0x2, bInPortArms 0x4)
constexpr uint32_t BioPawn_bCanUsePortArms = 0x00000002;   // v0.21.333
constexpr size_t BioPawn_CoverAction = 0x0A56;              // uint8 CoverAction
static_assert(BioPawn_CoverState == 0xA4C && BioPawn_CoverType == 0xA55 && BioPawn_CoverAction == 0xA56, "SDK LE1 ABioPawn cover bytes");
// v0.21.158 (D5 goto watch): what ABioPawn's native player cover test reads (SDK LE1 SFXGame_classes.h ABioPawn 0x097C-0x0994, flags 0x0A40)
constexpr size_t BioPawn_CoverPlayerInterval = 0x097C;      // float
constexpr size_t BioPawn_CoverNPCInterval = 0x0980;         // float
constexpr size_t BioPawn_CoverTimer = 0x0984;               // float
constexpr size_t BioPawn_CoverTestDistance = 0x0988;        // float
constexpr size_t BioPawn_CoverTestAngle = 0x0990;           // float
constexpr size_t BioPawn_CoverTestCameraAngle = 0x0994;     // float
constexpr uint32_t BioPawn_bTestNPCCover = 0x00000040;      // in BioPawn_CoverFlags
constexpr uint32_t BioPawn_bWasInCover = 0x01000000;        // in BioPawn_CoverFlags
static_assert(BioPawn_CoverPlayerInterval == 0x97C && BioPawn_CoverTimer == 0x984 && BioPawn_CoverTestDistance == 0x988 &&
              BioPawn_CoverTestAngle == 0x990 && BioPawn_CoverTestCameraAngle == 0x994, "SDK LE1 ABioPawn cover test fields");
// v0.21.103 (D6/D7): ABioPawn.CurrentEdge (ASFXDynamicEdgeMarker*), what the native CanDoCoverAction (+0xa970e0) reads for a lean
// (the edge's bStandLeanLeft/Right 0x8/0x10, bCrouchLeanLeft/Right 0x20/0x40 at +0x2A8), and nCoverLeanFlags (SDK LE1 SFXGame_classes.h)
constexpr size_t BioPawn_CurrentEdge = 0x08BC;
// v0.21.116 (D5, 001753: in PlayerInCover the client's A/D still gave move dir 0): what UpdatePlayerPosture reads (ABioPlayerController
// RemappedJoyRight/Up, set each tick from UPlayerInput RawJoyRight/Up by BioPlayerInput.PlayerInput, SFXGame.txt #16495) and the keys' axes
constexpr size_t BioPC_RemappedJoyRight = 0x0AD0;
constexpr size_t BioPC_RemappedJoyUp = 0x0AD4;
constexpr size_t PlayerInput_aBaseY = 0x0198;
constexpr size_t PlayerInput_aStrafe = 0x01B0;
constexpr size_t PlayerInput_aForward = 0x01A8;   // v0.21.159 (D5 goto watch; UPlayerInput.aForward, SDK LE1 Engine_classes.h)
static_assert(PlayerInput_aForward == 0x1A8, "SDK LE1 UPlayerInput.aForward");
constexpr size_t PlayerInput_RawJoyUp = 0x01D8;
constexpr size_t PlayerInput_RawJoyRight = 0x01DC;
static_assert(BioPC_RemappedJoyRight == 0xAD0 && BioPC_RemappedJoyUp == 0xAD4 && PlayerInput_aStrafe == 0x1B0 && PlayerInput_RawJoyRight == 0x1DC,
              "SDK LE1 ABioPlayerController.RemappedJoy* / UPlayerInput axes");
constexpr size_t BioPawn_CoverNormal = 0x07C0;   // v0.21.106: FVector CoverNormal (the cover faces -CoverNormal)
static_assert(BioPawn_CoverNormal == 0x7C0, "SDK LE1 ABioPawn.CoverNormal");
constexpr size_t BioPawn_CoverLeanFlags = 0x09A8;
constexpr size_t BioPawn_CoverLeanRequests = 0x09B0;   // v0.21.110: int nCoverLeanRequests (the AI's lean requests; the native +0xab0f30 reads it)
static_assert(BioPawn_CoverLeanRequests == 0x9B0, "SDK LE1 ABioPawn.nCoverLeanRequests");
static_assert(BioPawn_CurrentEdge == 0x8BC && BioPawn_CoverLeanFlags == 0x9A8, "SDK LE1 ABioPawn CurrentEdge / nCoverLeanFlags");
// v0.21.105: AActor.Modules (TArray<USFXModule*>, Engine_classes.h LE1), what the pawn tick's edge lookup (+0xa94750) searches, and
// USFXModule_Cover (SFXGame_classes.h LE1): EdgeMarkers, bEnabled 0x1 / bFoundLeftEdge 0x2 / bFoundRightEdge 0x4
constexpr size_t Actor_Modules = 0x0070;
constexpr size_t ModuleCover_EdgeMarkers = 0x00AC;
constexpr size_t ModuleCover_Flags = 0x00E4;
constexpr size_t Module_Owner = 0x0060;   // v0.21.121: AActor* USFXModule.Owner (Engine_classes.h LE1)
static_assert(Module_Owner == 0x60, "SDK LE1 USFXModule.Owner");
static_assert(Actor_Modules == 0x70 && ModuleCover_EdgeMarkers == 0xAC && ModuleCover_Flags == 0xE4, "SDK LE1 Actor.Modules / SFXModule_Cover");
// v0.20.63: APawn's crouch bits (Engine_classes.h LE1); BioSeqData_UseCover.GetCrouchByCoverType: the AI crouches at low cover
constexpr size_t Pawn_CrouchFlags = 0x063C;
constexpr uint32_t Pawn_bWantsToCrouch = 0x00000008, Pawn_bIsCrouched = 0x00000010, Pawn_bCanCrouch = 0x00000040;
static_assert(Pawn_CrouchFlags == 0x63C, "SDK LE1 APawn crouch bits");
// --- v0.19.0 co-op loop (src/Game/Port; Engine_classes.h / Engine_structs.h / SFXGame_classes.h, LE1) ----------------
constexpr size_t Actor_Acceleration = 0x0144;              // FVector (AActor)
constexpr size_t Actor_GeneratedEvents = 0x00E0;           // TArray<USequenceEvent*>
constexpr size_t Actor_HiddenFlags  = 0x0270;
constexpr uint32_t Actor_bHidden    = 0x00000002;
constexpr size_t Actor_CollideFlags = 0x0274;
constexpr size_t Actor_CollisionComponent = 0x01F4;        // v0.21.337: UPrimitiveComponent* (AActor)
constexpr uint32_t Actor_bCollideActors = 0x10000000;
constexpr uint32_t Actor_bBlockActors   = 0x80000000;
constexpr uint32_t Actor_bCollideWorld  = 0x20000000;      // v0.21.29: AActor.bCollideWorld in Actor_CollideFlags (Engine_classes.h LE1)
constexpr uint32_t Actor_bTickIsDisabled = 0x00000040;     // v0.21.327: in Actor_HiddenFlags (Engine_classes.h LE1 AActor 0x0270; native SetTickIsDisabled +0x2BF850: shr 6)
constexpr size_t Actor_Touching         = 0x00B0;          // v0.21.327: TArray<AActor*>
// v0.21.327 (E3836-1): the streaming triggers a pawn stands in, a TMap<FName trigger, FName level> (0x48 bytes, "MapProperty" in the SDK).
// BioTriggerStream.DoStasis (+0xB30660) adds or removes its trigger; +0xCD4CC0 then looks at the first entry: its level visible = out of
// stasis, else (or an empty table) into it: physics none, tick disabled. Only for pawns with bCollideWorld
constexpr size_t Pawn_StreamTriggers      = 0x0304;        // entries' data; Num at +8
constexpr size_t Pawn_StreamTriggersBits  = 0x0314;        // allocation bits, inline (4 dwords); a pointer at +0x10 when larger
constexpr size_t Pawn_StreamTriggersFree  = 0x0338;        // free entries among Num
constexpr size_t StreamTriggerEntry_Size  = 0x18;          // key FName, value FName, hash next, hash index
constexpr uint32_t Actor_bCanBeDamaged  = 0x00100000;      // v0.21.9: in Actor_CollideFlags (Engine_classes.h LE1 AActor 0x0274 [0x00100000])
constexpr size_t Pawn_DrivenVehicle = 0x0490;              // v0.21.149: APawn.DrivenVehicle (AVehicle*, Engine_classes.h LE1)
static_assert(Pawn_DrivenVehicle < 0x05A0, "LE1 APawn.DrivenVehicle before Health");
constexpr size_t Pawn_HealthInt = 0x05A0;                  // v0.21.9: int Health (APawn, Engine_classes.h LE1)
constexpr size_t Pawn_HealthMaxInt = 0x05A4;               // int HealthMax
constexpr size_t Actor_TeleportFlags = 0x0278;
constexpr uint32_t Actor_bJustTeleported = 0x00000400;
constexpr size_t Actor_PrePivot     = 0x012C;              // FVector (v0.21.351; LExSDK LE1 Engine_classes.h AActor.PrePivot)
constexpr size_t Actor_Physics      = 0x027C;              // byte EPhysics
constexpr uint8_t Physics_Walking   = 1;
constexpr uint8_t Physics_Interpolating = 7;   // v0.21.59: EPhysics PHYS_Interpolating (a matinee moves the actor)
constexpr uint8_t Physics_Falling   = 2;   // v0.20.102 (Engine_classes.h LE1 EPhysics PHYS_Falling = 2)
constexpr uint8_t Physics_None      = 0;   // v0.21.287 (Engine_classes.h LE1 EPhysics PHYS_None = 0)
constexpr uint8_t Physics_RigidBody = 10;
constexpr size_t AttachToActor_Flags  = 0x0118;           // v0.21.341: bDetach 0x1 (USeqAct_AttachToActor, Engine_classes.h LE1)
constexpr uint32_t AttachToActor_bDetach = 0x1u;
constexpr size_t Pawn_FlashLocation = 0x03B8;              // FVector (APawn)
constexpr size_t Pawn_ShotCount     = 0x0628;              // int
constexpr size_t Pawn_WalkFlags     = 0x063C;
constexpr uint32_t Pawn_bIsWalking  = 0x00000004;
constexpr size_t Pawn_PickupFlags   = 0x0640;
constexpr uint32_t Pawn_bCanPickupInventory = 0x00000080;  // LE2 0x10
constexpr uint32_t Pawn_bNoWeaponFiring     = 0x00020000;
constexpr uint32_t Pawn_bIsFemale          = 0x00000040;  // APawn.bIsFemale at 0x0640 (v0.20.37: shepcopy, as BioSPGame.SpawnPawn sets it)
constexpr size_t BioSPGame_DefaultHenchPawnClass = 0x04B0; // UClass* (ABioSPGame): SpawnPawn's class for a non-player pawn (v0.20.37)
// v0.20.39 (000671: shepcopy's copy drew all black): a pawn's mesh parts and their lighting, for probe "shepcopy look [fix]"
constexpr size_t Pawn_Mesh = 0x0480;                        // USkeletalMeshComponent* (APawn)
constexpr size_t BioPawn_GrenadeThrowState = 0x0A44;        // uint8 m_eGrenadeThrowAnimationState: 0 started, 1 grab, 2 throw, 3 finished (v0.21.307)
constexpr size_t BioPawn_Meshes = 0x0698;                   // TArray<USkeletalMeshComponent*> m_aoMeshes
constexpr size_t BioPawn_HeadMesh = 0x07EC;                 // m_oHeadMesh, then Hair 0x7F4, HeadGear 0x7FC, Visor 0x804, FacePlate 0x80C
constexpr size_t BioPawn_LightEnv = 0x0864;                 // ULightEnvironmentComponent* m_pLightEnvComponent
constexpr size_t Primitive_LightEnvironment = 0x013C;       // ULightEnvironmentComponent* (UPrimitiveComponent)
constexpr size_t Primitive_LightingChannels = 0x0188;       // FLightingChannelContainer (4 bytes)
constexpr size_t Struct_PropertySize = 0x0078;              // int PropertySize (UStruct, LExSDK LE1 Core_classes.h; v0.21.207, probe)
constexpr size_t Primitive_OctreeNodes = 0x0170;            // TArray<int> (UPrimitiveComponent; its Count = collision hash nodes; v0.21.210, probe)
constexpr size_t Actor_AllComponents = 0x0080;             // TArray<UActorComponent*> (AActor, LExSDK LE1 Engine_classes.h; v0.21.209, probe)
constexpr uint32_t Primitive_ShadowBits = 0x00940000;      // CastShadow 0x40000, bCastDynamicShadow 0x100000, bCastHiddenShadow 0x800000 (in +0x168)
constexpr uint32_t Primitive_bHiddenGame = 0x00000004;     // HiddenGame (in +0x168)
constexpr size_t MIC_Parent = 0x00EC;                       // UMaterialInterface* Parent (UMaterialInstance)
constexpr size_t MIC_VectorParams = 0x0108;                 // TArray<FVectorParameterValue> (0x28 each: value +0x00, name +0x20)
constexpr size_t MIC_ScalarParams = 0x0118;                 // TArray<FScalarParameterValue> (0x1C each: name +0x10, value +0x18)
constexpr size_t MeshComp_Materials = 0x0220;               // TArray<UMaterialInterface*> (UMeshComponent)
// v0.21.227 (probe `bones`, DownPoseLE1's unseen ragdoll): UPrimitiveComponent (SDK LE1 Engine_classes.h)
constexpr size_t PrimComp_Bounds = 0x008C;                  // FBoxSphereBounds: Origin, BoxExtent (FVector each), SphereRadius
constexpr size_t PrimComp_CachedMaxDrawDistance = 0x0158;   // float
constexpr size_t PrimComp_Flags168 = 0x0168;
constexpr uint32_t PrimComp_HiddenGame = 0x00000004, PrimComp_bOwnerNoSee = 0x00000010;
constexpr size_t PrimComp_LastRenderTime = 0x020C;          // float
constexpr size_t PrimComp_CollideFlags = 0x016C;            // v0.21.337: CollideActors 0x2, BlockZeroExtent 0x10, BlockNonZeroExtent 0x20 (Engine_classes.h LE1)
constexpr uint32_t PrimComp_CollideActors = 0x00000002, PrimComp_BlockZeroExtent = 0x00000010, PrimComp_BlockNonZeroExtent = 0x00000020;
// v0.21.338 (E3963-1): the component's own transform (Engine_classes.h LE1 UPrimitiveComponent); AbsoluteTranslation/Rotation/Scale in PrimComp_CollideFlags
constexpr size_t PrimComp_LocalToWorld = 0x00C0, PrimComp_CachedParentToWorld = 0x01A0;   // FMatrix; the origin is its 4th row (+0x30)
constexpr size_t PrimComp_Translation = 0x01E0, PrimComp_Rotation = 0x01EC;               // FVector, FRotator
constexpr uint32_t PrimComp_AbsoluteTranslation = 0x00100000, PrimComp_AbsoluteRotation = 0x00200000, PrimComp_AbsoluteScale = 0x00400000;
constexpr size_t SkelComp_PhysicsWeight = 0x029C, SkelComp_SpaceBases = 0x02B0, SkelComp_RootMotionMode = 0x0664;   // float, TArray<FMatrix>, byte (USkeletalMeshComponent)
static_assert(PrimComp_Bounds == 0x8C && PrimComp_Flags168 == 0x168 && PrimComp_LastRenderTime == 0x20C, "SDK LE1 UPrimitiveComponent");
constexpr size_t SkelMeshComp_SkeletalMesh = 0x0254;        // USkeletalMesh* (USkeletalMeshComponent)
constexpr size_t LightEnv_Flags = 0x00A0;                   // ULightEnvironmentComponent bitfield
constexpr uint32_t LightEnv_bEnabled = 0x00000001;
static_assert(BioPawn_HeadMesh + 0x20 == 0x080C && BioPawn_LightEnv == 0x0864 && Primitive_LightingChannels == 0x0188 &&
              MeshComp_Materials == 0x0220 && SkelMeshComp_SkeletalMesh == 0x0254, "SDK LE1 BioPawn / mesh components");
// v0.20.40 (000681: the copy stayed black with our mesh and materials): the light environment's state, for probe "shepcopy light"
constexpr size_t ActorComponent_Owner = 0x0078;             // AActor* (UActorComponent)
constexpr size_t ActorComponent_Flags = 0x0080;             // bAttached 0x1, bNeedsReattach 0x4, bNeedsUpdateTransform 0x8
constexpr size_t Primitive_LightFlags = 0x0168;             // bAcceptsLights 0x01000000, bAcceptsDynamicLights 0x02000000, CastShadow 0x40000
constexpr size_t LightEnv_AffectedComponents = 0x0088;      // TArray<UPrimitiveComponent*>
constexpr size_t LightEnv_DominantLight = 0x0098;           // ULightComponent* AffectingDominantLight
constexpr size_t DynLightEnv_Lights = 0x00A4;               // TArray<ULightComponent*> (UDynamicLightEnvironmentComponent)
constexpr size_t DynLightEnv_State = 0x00C4;                // FPointer (native state; null = never updated)
constexpr size_t DynLightEnv_AmbientShadowColor = 0x00E8;   // FLinearColor
constexpr size_t DynLightEnv_AmbientGlow = 0x00F8;          // FLinearColor
constexpr size_t DynLightEnv_AmbientScalar = 0x01A0;        // float fAmbientScalar
constexpr size_t DynLightEnv_Flags = 0x01A8;                // bCastShadows 0x1, bDynamic 0x8, bIsCharacterLightEnvironment 0x200
constexpr size_t DynLightEnv_Quality = 0x01B0;              // uint8 eQuality
static_assert(ActorComponent_Owner == 0x78 && LightEnv_AffectedComponents == 0x88 && DynLightEnv_State == 0xC4 &&
              DynLightEnv_Flags == 0x1A8 && Primitive_LightFlags == 0x168, "SDK LE1 light environment");
// v0.20.42 (000691: the copy's env lights nothing though attached): the env's own lights and update settings
constexpr uint32_t LightEnv_bForceFullUpdate = 0x00000002;  // in LightEnv_Flags
constexpr size_t DynLightEnv_OverriddenBounds = 0x00CC;     // FBoxSphereBounds (Origin, BoxExtent, SphereRadius)
constexpr size_t DynLightEnv_BoundsOffset = 0x0124;         // FVector vBoundsOffset
constexpr size_t DynLightEnv_InvisibleUpdateTime = 0x0134;  // float
constexpr size_t DynLightEnv_MinTimeBetweenFullUpdates = 0x013C;   // float
constexpr size_t DynLightEnv_LightDistance = 0x014C;        // float
constexpr size_t Light_SceneInfo = 0x0088;                  // FPointer (ULightComponent; null = not in the scene)
constexpr size_t Light_Brightness = 0x0130;                 // float
constexpr size_t Light_Color = 0x0134;                      // FColor (B, G, R, A in memory)
constexpr size_t Light_Flags = 0x0148;                      // bEnabled 0x1, CastShadows 0x2, bForceDynamicLightEnvUpdate 0x100000
constexpr size_t Light_LightEnvironment = 0x014C;           // ULightEnvironmentComponent*
constexpr size_t Light_LightingChannels = 0x0194;           // FLightingChannelContainer
constexpr size_t Actor_LastRenderTime = 0x0250;             // float (AActor)
// v0.20.43 (ME1 QA: walk or slide from the logs): the anim tree, for probe "animwatch"
constexpr size_t SkelMeshComp_Animations = 0x026C;          // UAnimNode* (USkeletalMeshComponent), the tree's root
constexpr size_t AnimObject_SkelComponent = 0x0060;         // USkeletalMeshComponent* (UAnimObject, before UAnimNode at 0x68)
constexpr size_t AnimNode_NodeName = 0x00C0;                // FName (UAnimNode)
constexpr size_t AnimNode_TotalWeight = 0x00D0;             // float NodeTotalWeight
constexpr size_t AnimNode_Flags = 0x00E0;                   // bRelevant 0x1
constexpr size_t AnimBlend_Children = 0x00E8;               // TArray<FAnimBlendChild> (UAnimNodeBlendBase)
constexpr size_t AnimBlendChild_Size = 0x0040;
constexpr size_t AnimBlendChild_Name = 0x0020;              // FName
constexpr size_t AnimBlendChild_Anim = 0x0028;              // UAnimNode*
constexpr size_t AnimBlendChild_Weight = 0x0030;            // float
constexpr size_t AnimBlendList_ActiveChild = 0x0114;        // int ActiveChildIndex (UAnimNodeBlendList)
// v0.21.17 (D8, 14 Nov: the host's lean snapped on clients): UBioAnimNodeCover2Actions' own blend times, Default2Lean (0x124) and
// Lean2Default (0x128), then PopUp, Peek, PartialLean, PartialPopUp, Aimback, a pair each (SFXGame_classes.h LE1); and
// UBioAnimNodeCover2Transition's state (EBioAnimNodeCover2Transition: 0 Intro, 1 Body, 2 Outro) and bSkipIntro
constexpr size_t Cover2Actions_BlendTimes = 0x0124;
constexpr size_t Cover2Transition_Flags = 0x0134;
constexpr uint32_t Cover2Transition_bSkipIntro = 0x00000020;
constexpr size_t Cover2Transition_CurrentState = 0x013C;
static_assert(Cover2Actions_BlendTimes == 0x124 && Cover2Transition_Flags == 0x134 && Cover2Transition_CurrentState == 0x13C, "SDK LE1 Cover2 nodes");
// v0.21.54 (F2, me1-qa 001557: after the Eden Ashley intro the client's Kaidan stood in an A-pose, its anim times frozen): the
// matinee state BioPawn.BeginAnimControl / FinishAnimControl keep (SFXGame.txt #5895/#5906; LExSDK LE1 SFXGame_classes.h
// UBioPawnBehavior m_aBackupAnimSets 0x34C, m_bInMatinee 0x578 bit 0x80; Engine_classes.h USkeletalMeshComponent AnimSets 0x31C,
// bUpdateSkelWhenNotRendered 0x438 bit 0x4, bPauseAnims 0x438 bit 0x10000000)
// v0.21.58 (E2155-1: the camera stayed a fov-20 talk shot after a forced end): ASFXCameraNativeBase.CurrentCameraMode (LExSDK LE1
// SFXGame_classes.h, 0x568), the camera mode the player's camera runs now
constexpr size_t SFXCamera_CurrentCameraMode = 0x0568;
static_assert(SFXCamera_CurrentCameraMode == 0x568, "SDK LE1 ASFXCameraNativeBase");
constexpr size_t SFXCamera_Flags58C = 0x058C;               // v0.21.410 (E2155-1): bDisabled, the view stays on its last picture
constexpr uint32_t SFXCamera_bDisabled = 0x00000001;
static_assert(SFXCamera_Flags58C == 0x58C && SFXCamera_bDisabled == 0x1, "SDK LE1 ASFXCameraNativeBase bDisabled");
constexpr size_t PawnBehavior_BackupAnimSets = 0x034C;      // TArray<UAnimSet*>
constexpr size_t PawnBehavior_MatineeFlags = 0x0578;
constexpr uint32_t PawnBehavior_bInMatinee = 0x00000080;
constexpr uint32_t PawnBehavior_bIsFeigningDeath = 0x04000000;   // v0.21.224: m_bIsFeigningDeath, same dword (SDK LE1 SFXGame_classes.h)
constexpr uint32_t PawnBehavior_bCanUseDeathCapabilities = 0x08000000;   // v0.21.389: same dword (UBioPawnBehavior.m_bCanUseDeathCapabilities)
constexpr size_t PawnBehavior_DeathCapabilityTime = 0x056C;     // v0.21.389: float m_fDeathCapabilityActivationTime (2 s)
static_assert(PawnBehavior_bCanUseDeathCapabilities == (PawnBehavior_bIsFeigningDeath << 1) && PawnBehavior_DeathCapabilityTime + 0xC == PawnBehavior_MatineeFlags,
              "SDK LE1 UBioPawnBehavior death capability");
constexpr size_t PawnBehavior_RemainInRagdoll = 0x0530;         // v0.21.224: int m_nRemainInRagdoll (FeignDeath counts it; >0 keeps a ragdoll down)
static_assert(PawnBehavior_RemainInRagdoll == 0x530 && PawnBehavior_bIsFeigningDeath == (1u << 26), "SDK LE1 UBioPawnBehavior feign death");
constexpr size_t SkelMeshComp_AnimSets = 0x031C;            // TArray<UAnimSet*>
constexpr size_t SkelMeshComp_Flags438 = 0x0438;
constexpr uint32_t SkelMeshComp_bUpdateSkelWhenNotRendered = 0x00000004;
constexpr uint32_t SkelMeshComp_bPauseAnims = 0x10000000;
static_assert(PawnBehavior_BackupAnimSets == 0x34C && PawnBehavior_MatineeFlags == 0x578 && SkelMeshComp_AnimSets == 0x31C &&
              SkelMeshComp_Flags438 == 0x438, "SDK LE1 matinee anim control");
constexpr size_t AnimSeq_Name = 0x00E8;                     // FName AnimSeqName (UAnimNodeSequence)
constexpr size_t AnimSeq_Rate = 0x0110;                     // float
constexpr size_t AnimSeq_CurrentTime = 0x0114;              // float
constexpr size_t AnimSeq_Flags = 0x0130;                    // bPlaying 0x1, bLooping 0x2
static_assert(AnimObject_SkelComponent == 0x60 && SkelMeshComp_Animations == 0x26C && AnimNode_TotalWeight == 0xD0 && AnimBlend_Children == 0xE8 &&
              AnimBlendChild_Anim == 0x28 && AnimSeq_Rate == 0x110 && AnimSeq_Flags == 0x130, "SDK LE1 anim nodes");
// v0.20.46 (000702: velocity set, the tree still on Posture): ME1's Bio locomotion nodes and the behavior's move state, for probe "animtree"
constexpr size_t BlendByAction_CurrentAnimNode = 0x04E8;    // uint8 m_eCurrentAnimNode (UBioAnimNodeBlendByAction)
constexpr size_t BioBlend_RemainingTime = 0x0104;           // v0.21.108: float m_fRemainingTime (UBioAnimNodeBlendBase)
constexpr size_t BioBlend_Flags = 0x0118;                   // v0.21.108: m_bIsBlending 0x1, m_bTriggerTimeBlend 0x2, m_bBlendDirect 0x4
static_assert(BioBlend_RemainingTime == 0x104 && BioBlend_Flags == 0x118, "SDK LE1 UBioAnimNodeBlendBase blend state");
constexpr size_t BioBlend_TotalTime = 0x0108;               // v0.21.323: float m_fTotalBlendTime (UBioAnimNodeBlendBase)
constexpr size_t BioBlend_TargetWeight = 0x010C;            // float m_fTargetWeight (UBioAnimNodeBlendBase)
constexpr size_t BioBlend_LastChild = 0x0110;               // int m_nLastChild
constexpr size_t BioBlend_TargetChild = 0x0114;             // int m_nTargetChild
constexpr size_t BlendState_Behavior = 0x012C;              // UBioAnimNodeBlendStateBehavior* m_oBehavior (UBioAnimNodeBlendState)
constexpr size_t BlendState_ActiveChild = 0x0134;           // int m_nActiveChild
constexpr size_t BlendScalar_Behavior = 0x013C;             // UBioAnimNodeBlendScalarBehavior* m_oBehavior (UBioAnimNodeBlendScalar)
constexpr size_t BlendScalar_Current = 0x0158;              // float m_fCurrentScalar
constexpr size_t BlendScalar_Target = 0x015C;               // float m_fTargetScalar
constexpr size_t Pawn_GroundSpeed = 0x055C;                 // float GroundSpeed (APawn, Engine_classes.h LE1; v0.20.98 bodymove 128)
constexpr size_t BlendSpeed_Current = 0x013C;               // float m_fCurrentSpeed (UBioAnimNodeBlendSpeed)
// v0.20.97 (ME1 QA's 001036, problem 7: NonCombatSpeed reads 0 at 199 u/s): the rest of UBioAnimNodeBlendSpeed (LExSDK LE1
// SFXGame_classes.h). SpeedType: EBioAnim_SpeedType (E:\ME LE 1 Dump\SFXGame.txt #8184) 0 Standard, 1 Starting, 2 Snapshot.
constexpr size_t BlendSpeed_WalkSpeed = 0x0128;             // float WalkSpeed
constexpr size_t BlendSpeed_RunSpeed = 0x012C;              // float RunSpeed
constexpr size_t BlendSpeed_StartSpeed = 0x0138;            // float m_fStartSpeed
constexpr size_t BlendSpeed_Flags = 0x0144;                 // m_bIsStarting 0x1, m_bIsStarted 0x2
constexpr size_t BlendSpeed_SpeedType = 0x0148;             // uint8 SpeedType
static_assert(BlendSpeed_Current == BlendSpeed_StartSpeed + 4 && BlendSpeed_Flags == BlendSpeed_Current + 8 && BlendSpeed_SpeedType == BlendSpeed_Flags + 4,
              "SDK LE1 UBioAnimNodeBlendSpeed");
constexpr size_t StateMoveBeh_LastPhys = 0x008C;            // int m_nLastPhys (UBioAnimNodeBlendStateMovementBehavior)
constexpr size_t StateMoveBeh_Flags = 0x0090;               // bUseSprint 0x1, bUseSnapshotSpeed 0x2, bUseSnapshotStartSpeed 0x4, bUseDirStartControl 0x8, m_bIsStarted 0x10
constexpr size_t EpicBehavior_CurrentActionState = 0x0344;  // uint8 m_eCurrentActionState (UBioEpicPawnBehavior)
constexpr size_t PawnBehavior_MoveStartElapsed = 0x0458;    // float m_fMoveStartElapsedTime (UBioPawnBehavior)
constexpr size_t PawnBehavior_MoveStopElapsed = 0x045C;     // float m_fMoveStopElapsedTime
constexpr size_t PawnBehavior_StartSpeedSnapshot = 0x0464;  // float m_fAnimMoveStartSpeedSnapshot
constexpr size_t PawnBehavior_DesiredMaxSpeed = 0x04C4;     // float m_fDesiredMaxSpeed
static_assert(BlendByAction_CurrentAnimNode == 0x4E8 && BlendState_ActiveChild == 0x134 && BlendScalar_Current == 0x158 &&
              StateMoveBeh_Flags == 0x90 && EpicBehavior_CurrentActionState == 0x344 && PawnBehavior_DesiredMaxSpeed == 0x4C4, "SDK LE1 Bio anim nodes");
static_assert(DynLightEnv_BoundsOffset == 0x124 && DynLightEnv_LightDistance == 0x14C && Light_Brightness == 0x130 &&
              Light_LightEnvironment == 0x14C && Light_LightingChannels == 0x194 && Actor_LastRenderTime == 0x250, "SDK LE1 lights");
// v0.20.49 (the squad menu's Gear and Mods; SFXGame_classes.h / _structs.h LE1, the inventory screens' script in the ME1 dump)
constexpr size_t PawnBehavior_Equipment = 0x0424;          // UBioEquipment* m_oEquipment (UBioPawnBehavior)
constexpr size_t PawnBehavior_ItemInterface = 0x042C;      // UBioPawnItemInterface* m_oItemInterface
constexpr size_t PawnBehavior_PawnAttributes = 0x0310;     // UBioAttributesEpicPawn* m_PawnAttributes (UBioEpicPawnBehavior)
constexpr size_t AttrPawn_EquipFlags = 0x0EB0;             // UBioAttributesPawn: m_EquipPistol 0x1 .. m_EquipOmniTool 0x100
constexpr uint32_t Equip_Pistol = 0x1, Equip_Assault = 0x2, Equip_Shotgun = 0x4, Equip_Sniper = 0x8, Equip_ArmorLight = 0x10,
                   Equip_ArmorMedium = 0x20, Equip_ArmorHeavy = 0x40, Equip_BioAmp = 0x80, Equip_OmniTool = 0x100;
constexpr size_t PawnType_Appearance = 0x0188;             // UBio_Appr_Character* m_oAppearance (UBioPawnType)
constexpr size_t ApprCharacter_ItemRaceType = 0x0189;      // uint8 m_ItemRaceType (UBio_Appr_Character)
constexpr size_t Equipment_Equipped = 0x006C;              // UBioItemEquippable* m_aEquipped[5] (UBioEquipment): 1 armor, 2 grenade, 3 omni-tool, 4 bio-amp
constexpr size_t Equipment_QuickSlots = 0x0094;            // ABioWeapon* m_QuickSlotArray[4], by ranged type
constexpr uint8_t Equipment_SlotPistol = 0;                // EBioItemWeaponRangedType.ITEM_WEAPON_RANGED_PISTOL
constexpr size_t Equipment_Flags = 0x00B4;                 // m_bIsQuickSlotActive 0x1, m_bAreWeaponsHidden 0x2 (UBioEquipment)
constexpr uint32_t Equipment_bQuickSlotActive = 0x1;
constexpr size_t Equipment_QuickSlotCurrent = 0x00B8;      // uint8 m_eQuickSlotCurrent (the ranged type in hand)
constexpr size_t BioWeapon_Item = 0x03F0;                  // UBioItemWeapon* m_oItem (ABioWeapon)
// v0.21.292 (#4 of the 19 Dec session, me1-qa 003549/003566): USFXWeaponStatsBase* Stats (ABioWeaponRanged; its aim modes give the zoom
// FOV, the scope and the camera setup), made by InitializeWeapon only when the Instigator is human-controlled; AActor.Instigator
constexpr size_t WeaponRanged_Stats = 0x04C0;
constexpr size_t Actor_Instigator = 0x01A4;
static_assert(WeaponRanged_Stats == 0x4C0 && Actor_Instigator == 0x1A4, "SDK LE1 ABioWeaponRanged.Stats, AActor.Instigator");
constexpr size_t Item_Attributes = 0x009C;                 // UBioAttributesItem* m_oAttributes (UBioItem)
constexpr size_t Item_ID = 0x00A4;                         // int m_nID
constexpr size_t Item_Flags = 0x00B0;                      // v0.21.2: m_bNewInInventory 0x1, bJunkItem 0x2 (UBioItem; SDK LE1 SFXGame_classes.h)
constexpr uint32_t Item_bJunkItem = 0x00000002;
static_assert(Item_Flags == 0xB0, "SDK LE1 UBioItem bJunkItem");
constexpr size_t ItemSoph_Manufacturer = 0x00E4;           // int m_manufacturer (UBioItemSophisticated)
constexpr size_t ItemSoph_Level = 0x00EA;                  // uint8 m_eSophistication
constexpr size_t ItemEquip_Type = 0x00EC;                  // uint8 m_eEquipmentType (UBioItemEquippable): 1 armor, 2 omni, 3 weapon, 4 bio-amp, 5 grenade
constexpr size_t ItemXModdable_SlotSpecs = 0x00F0;         // TArray<FBioItemXModdableSlotSpec> (0x14: TArray<UBioItemXMod*> m_xMods, int m_type @0x10)
constexpr size_t SlotSpec_Stride = 0x14, SlotSpec_Type = 0x10;
constexpr size_t ItemWeaponRanged_Type = 0x0138;           // uint8 m_eWeaponRangedType: 0 pistol, 1 shotgun, 2 assault, 3 sniper
constexpr size_t ItemXMod_Type = 0x00EC;                   // int m_type (UBioItemXMod)
constexpr size_t ItemArmor_Type = 0x0100;                   // uint8 m_eArmorType (UBioItemArmor): 1 clothing, 2 light, 3 medium, 4 heavy
constexpr size_t ItemAttr_Name = 0x00E8;                   // int m_Name, a strref (UBioAttributesItem)
constexpr size_t ItemAttr_RaceType = 0x00F8;               // uint8 m_RaceType (UBioAttributesItem): 0 any, 1 human, 2 turian, 3 quarian, 4 krogan
static_assert(PawnBehavior_Equipment == 0x424 && AttrPawn_EquipFlags == 0xEB0 && Equipment_QuickSlots == 0x94 &&
              BioWeapon_Item == 0x3F0 && ItemXModdable_SlotSpecs == 0xF0 && ItemWeaponRanged_Type == 0x138 && ItemAttr_RaceType == 0xF8, "SDK LE1 items");
constexpr size_t PawnBehavior_AnimMoveSpeedSnapshot = 0x0460;   // float (UBioPawnBehavior.m_fAnimMoveSpeedSnapshot)
constexpr size_t Behavior_Shield    = 0x01E4;              // UBioShield* m_oShield (UBioActorBehavior)
constexpr size_t Shield_Attributes  = 0x006C;              // UBioAttributesShield* m_pAttributes (UBioShield)
constexpr size_t ShieldAttr_DamageCapacity = 0x01A8;       // float: the shield's current points (UBioAttributesShield)
constexpr uint32_t Behavior_bIsDead = 0x00000040;          // in Behavior_Flags274 (PORT_LE1_LE2.md §2)
constexpr uint32_t Behavior_bActive = 0x00000008;          // v0.21.7: UBioActorBehavior bActive, in Behavior_Flags274 (SFXGame_classes.h LE1: 0x0274 [0x8])
// v0.21.12 (D1/D8, ME1 shots on other screens): ABioWeaponRanged (SFXGame_classes.h LE1). Its ShotCount is the weapon's own
// (TickFire raises it, FireOn resets it to 0); ME1 never moves Pawn.ShotCount / FlashLocation for its weapons.
constexpr size_t WeaponRanged_ShotCount = 0x04DC;          // int ShotCount
constexpr size_t WeaponRanged_StartFireTime = 0x04D4;      // v0.21.14: float StartFireTime (FireOn sets it when it resets ShotCount)
constexpr size_t WeaponRanged_Flags548  = 0x0548;          // bTriggerPulled 0x1 ... m_isFiring 0x8, m_bOverheated 0x10
constexpr uint32_t WeaponRanged_bIsFiring = 0x00000008;
constexpr uint32_t WeaponRanged_bIsMuzzleFlashVFXEnabled = 0x00000040;
constexpr uint8_t WeaponVfx_MuzzleFlash = 1;               // v0.21.70: BIO_WEAPON_VISUAL_EFFECT_MUZZLE_FLASH (the per-shot flash)
constexpr size_t BioVisualEffect_oSoundCue = 0x0434;       // v0.21.383: USoundCue* (SDK LE1 ABioVisualEffect); for the muzzle flash: the shot's sound
constexpr uint8_t WeaponVfx_WhileFiring = 5;               // EBioWeaponVisualEffect BIO_WEAPON_VISUAL_EFFECT_WHILE_FIRING (SFXGame.txt #10987)
static_assert(WeaponRanged_ShotCount == 0x04DC && WeaponRanged_Flags548 == 0x0548, "SDK LE1 ABioWeaponRanged");
constexpr size_t EpicBehavior_Squad = 0x02F8;              // ABioBaseSquad* (UBioEpicPawnBehavior)
constexpr size_t GameModeBase_Flags = 0x00C8;              // USFXGameModeBase
constexpr uint32_t GameModeBase_bAllowSave = 0x00001000;   // a mode that forbids saving (v0.19.0: a client's modes all do)
constexpr size_t SFXEngine_CurrentSaveGame = 0x01E8;       // USFXSaveGame* (USFXEngine, a standalone object in LE1)
// v0.21.239 (me1-qa 002888: probe saverecords read 0 while the Load screen showed six saves): USFXEngine.Saves, the scanned save list
// the LE Load screen shows (TArray<FSFXSaveRecord>, LExSDK LE1 SFXGame_classes.h 0x0108); FSFXSaveRecord (SFXGame_structs.h) 0xA7,
// padded to 0xA8 by its FStrings (as GetSaveRecordByFilename's 0xA8 below): sDisplayName 0x4C, Filename 0x5C
constexpr size_t SFXEngine_Saves = 0x0108;
constexpr size_t SFXSaveRecord_Size = 0xA8;
constexpr size_t SFXSaveRecord_DisplayName = 0x4C;
constexpr size_t SFXSaveRecord_Filename = 0x5C;
static_assert(SFXEngine_Saves == 0x108 && SFXSaveRecord_Filename == SFXSaveRecord_DisplayName + 0x10, "SDK LE1 USFXEngine.Saves / FSFXSaveRecord");
constexpr size_t SaveGameRecord_Size = 0xE8;          // v0.20.19: FSaveGameRecord (SDK LE1 SFXGame_structs.h)
constexpr size_t SaveGameRecord_Filename = 0x70;      // FString m_filename
constexpr size_t SaveGame_Filename  = 0x03EC;              // FString (USFXSaveGame, LE1)
constexpr size_t GlobalVars_IntVariables = 0x0070;         // TArray<int> (UBioGlobalVariableTable)
constexpr size_t GlobalVars_FloatVariables = 0x0080;       // TArray<float>
constexpr size_t ArtPlaceable_Behavior = 0x0364;           // UBioArtPlaceableBehavior* m_oBehavior (ABioArtPlaceable; doors)
// v0.21.199 (probe doorinfo; LExSDK LE1 SFXGame_classes.h)
constexpr size_t ArtPlaceable_PlaceableMesh = 0x037C;      // UMeshComponent* (ABioArtPlaceable)
constexpr size_t ArtPlaceable_FSM = 0x03B4;                // UBioFSMComponent*
constexpr size_t ArtPlaceableBehavior_LastState = 0x0310;  // FName m_nmLastState (UBioArtPlaceableBehavior)
constexpr size_t FSMComp_PendingState = 0x0090;            // UBioState* (UBioFSMComponent; CurrentState 0x88)
constexpr size_t FSMComp_PendingChange = 0x00A0;           // uint8 PendingStateChange
constexpr size_t BioState_StateName = 0x0070;              // FName (UBioState)
constexpr size_t BioDoor_PlayerWithinProximity = 0x0408;  // APawn* m_oPlayerWithinDoorProximity (ABioDoor; v0.20.56)
constexpr size_t ActorBehavior_UseRange = 0x0250;           // v0.21.398: float m_fUseRange (UBioActorBehavior, SDK LE1 SFXGame_classes.h)
constexpr uint32_t ActorBehavior_bUseRangeOverride = 0x00040000;   // v0.21.398: of the flags at 0x0274
constexpr size_t BioActorType_UseRange = 0x00C4;           // v0.21.398: float m_fUseRange (UBioActorType)
constexpr size_t BioDoor_FarCloseDistance = 0x0410;       // float m_fFarCloseDistance (ABioDoor; default 1000)
constexpr size_t SeqObj_ParentSequence = 0x0070;           // USequence* (USequenceObject)
// v0.19.0 story borrowing (ME3's SquadStoryBorrow): what the story is doing with an actor
constexpr size_t Actor_LatentActions   = 0x00F0;           // TArray<USeqAct_Latent*> (AActor; LE2 0x100)
constexpr size_t Interp_GroupInst      = 0x011C;           // TArray<UInterpGroupInst*> (USeqAct_Interp)
constexpr size_t Interp_Flags          = 0x01D0;           // (LE2 0x170)
constexpr uint32_t Interp_bIsPlaying   = 0x00000001;
constexpr uint32_t Interp_bPaused      = 0x00000002;
constexpr uint32_t Interp_bLooping     = 0x00000020;
constexpr size_t InterpGroupInst_Group = 0x0070;           // UInterpGroup*
constexpr size_t InterpGroupInst_GroupActor = 0x0078;      // AActor*
constexpr size_t InterpGroup_GroupAnimSets = 0x0078;       // TArray<UAnimSet*> (v0.21.353; LExSDK LE1 Engine_classes.h UInterpGroup)
constexpr size_t Pawn_CylinderComponent = 0x0488;            // APawn.CylinderComponent (UCylinderComponent*)
constexpr size_t CylinderComponent_CollisionHeight = 0x0220; // UCylinderComponent.CollisionHeight (float)
static_assert(Pawn_CylinderComponent == 0x0488 && CylinderComponent_CollisionHeight == 0x0220, "SDK LE1 APawn.CylinderComponent, UCylinderComponent.CollisionHeight");
constexpr size_t InterpGroup_GroupName = 0x0088;           // FName (LE2 0x78)
constexpr size_t AreaTransition_AreaName = 0x00F8;         // FName (UBioSeqAct_AreaTransition, LExSDK LE1 SFXGame_classes.h); v0.21.424
constexpr size_t SeqOp_OutputLinks     = 0x0098;           // TArray<FSeqOpOutputLink> (USequenceOp)
constexpr size_t SeqOp_ActivateCount   = 0x00CC;           // int, transient
// v0.19.1 PortScenes (ME3's CutsceneWatch scene ops, WORKLIST_2026-10-20 R1): op inputs and variables, matinee data
constexpr size_t SeqOp_InputLinks      = 0x0088;           // TArray<FSeqOpInputLink> (USequenceOp)
constexpr size_t SeqOp_Flags           = 0x00D4;           // bActive 0x1 (USequenceOp: the latent op is running; LExSDK LE1 Engine_classes.h)
static_assert(SeqOp_Flags == 0xD4, "SDK LE1 SequenceOp.bActive");
constexpr uint32_t SeqOp_bActive = 0x00000001;              // v0.21.310
constexpr size_t SeqOp_VariableLinks   = 0x00A8;           // TArray<FSeqVarLink>
constexpr size_t SeqInputLink_Stride   = 0x002C;           // FSeqOpInputLink (LE3 0x28)
constexpr size_t SeqInputLink_Flags    = 0x0028;           // bHasImpulse 1, bDisabled 2
constexpr uint32_t SeqInputLink_bHasImpulse = 0x00000001;
constexpr uint32_t SeqInputLink_bDisabled = 0x00000002;   // v0.20.75 (LExSDK LE1 FSeqOpInputLink: bDisabled bit 2)
// v0.20.76 (census G): UBioSeqAct_AutoSave (SFXGame_classes.h LE1): bShowSaveGui 1, bAbort 2 in the dword at 0x110
constexpr size_t AutoSave_Flags = 0x0110;
constexpr uint32_t AutoSave_bAbort = 0x00000002;
constexpr size_t SeqInputLink_ActivateDelay = 0x0024;       // v0.21.310: float (FSeqOpInputLink, LExSDK LE1 Engine_structs.h)
static_assert(SeqInputLink_ActivateDelay + 4 == SeqInputLink_Flags, "ActivateDelay sits before the flags word (LE1)");
static_assert(SeqInputLink_Flags + 4 == SeqInputLink_Stride, "the flags word ends FSeqOpInputLink (LE1)");
constexpr size_t SeqVarLink_Stride     = 0x004C;           // FSeqVarLink
constexpr size_t SeqVarLink_LinkedVariables = 0x0000;      // TArray<USequenceVariable*>
constexpr size_t SeqVarLink_LinkDesc   = 0x0010;           // FString
constexpr size_t SeqVarObject_ObjValue = 0x00AC;           // UObject* (USeqVar_Object)
constexpr size_t Interp_InterpData     = 0x019C;           // UInterpData* (USeqAct_Interp)
constexpr size_t Interp_Position       = 0x01B0;           // float
// v0.21.290 (a player joins a running cutscene partway, DECISIONS bc8cb9c4; SDK LE1 Engine_classes.h USeqAct_Interp, UInterpData;
// Engine_f_structs.h USeqAct_Interp_execSetPosition_Parms)
constexpr size_t Gate_Flags            = 0x0100;           // v0.21.329: USeqAct_Gate.bOpen 0x1 (AutoCloseCount 0xF8, CurrentCloseCount 0xFC; open by default)
constexpr uint32_t Gate_bOpen          = 0x00000001;
constexpr size_t Interp_PlayRate       = 0x01AC;           // float
constexpr size_t Interp_ForceStartPosition = 0x01B4;       // float: where Play starts when bForceStartPos is on
constexpr uint32_t Interp_bForceStartPos = 0x00000800;     // in Interp_Flags (0x01D0)
constexpr size_t InterpData_InterpLength = 0x00B8;         // float (UInterpData)
static_assert(Interp_PlayRate + 4 == Interp_Position && Interp_Position + 4 == Interp_ForceStartPosition && InterpData_InterpLength == 0xB8,
              "SDK LE1 USeqAct_Interp PlayRate/Position/ForceStartPosition, UInterpData InterpLength");
constexpr size_t InterpData_InterpGroups = 0x0090;         // TArray<UInterpGroup*> (UInterpData)
// v0.19.1 (R1.4): spawner ids: an actor factory op's spawn count (its "Spawned" variable holds the last one)
constexpr size_t ActorFactory_SpawnedCount = 0x0164;       // int (USeqAct_ActorFactory)
constexpr size_t Actor_Base            = 0x019C;           // AActor*
constexpr size_t Actor_Owner           = 0x0194;           // AActor* (v0.20.11: a TechBeacon's caster, BioSpawnBeacon.SpawnBeacon's SetOwner)
constexpr size_t SeqOutputLink_Stride  = 0x0038;           // FSeqOpOutputLink (LE3 0x34)
constexpr size_t SeqOutputLink_Links   = 0x0000;
constexpr size_t SeqOutputLink_LinkDesc = 0x0010;          // v0.21.300: FString LinkDesc ("Succeeded")
constexpr size_t SeqOutputLink_LinkedOp = 0x0028;          // v0.21.300: USequenceOp*: a sub-sequence's SeqAct_FinishSequence behind this output
constexpr size_t SeqOutputLink_ActivateDelay = 0x0030;      // v0.21.310: float (FSeqOpOutputLink)
constexpr size_t SeqOutputLink_Flags   = 0x0034;
static_assert(SeqOutputLink_ActivateDelay + 4 == SeqOutputLink_Flags, "ActivateDelay sits before the flags word (LE1)");
static_assert(SeqOutputLink_LinkedOp + 0x0C == SeqOutputLink_Flags, "SDK LE1 FSeqOpOutputLink: LinkedOp, ActivateDelay, flags");
constexpr uint32_t SeqOutputLink_bHasImpulse = 0x00000001;
constexpr uint32_t SeqOutputLink_bDisabled = 0x00000002;     // v0.21.61 (LExSDK LE1 Engine_structs.h FSeqOpOutputLink: bDisabled bit 2)
constexpr size_t SeqOutputInputLink_Stride = 0x000C;
constexpr size_t SeqOutputInputLink_LinkedOp = 0x0000;
constexpr size_t SeqOutputInputLink_InputLinkIdx = 0x0008;
constexpr size_t SeqEvent_Originator   = 0x00FC;           // AActor* (USequenceEvent)
constexpr size_t Sequence_SequenceObjects = 0x00DC;       // v0.21.394: TArray<USequenceObject*> (USequence, LExSDK LE1 Engine_classes.h)
constexpr size_t SeqEvent_Instigator   = 0x0104;
// v0.21.398 (LExSDK LE1 SFXGame_classes.h; SFXGame.txt #18869): the node an op member stands for is its index in the stage's array
constexpr size_t OverrideStage_Stage   = 0x0138;           // AActor* m_aStage (UBioSeqAct_OverrideStagePlacement)
constexpr size_t BioStage_PlacementOverride = 0x0294;      // AActor* [9] m_oPlacementOverride (ABioStage)
constexpr int BioStage_PlacementOverrideCount = 9;
constexpr size_t LeaveStation_ExitMethod = 0x0100;         // byte m_ExitMethod (UBioSeqAct_LeaveActionStation; EBioActionStationExitCondition, 3 = interrupt)
// v0.21.412: BioStage* m_stage of the running talk (UBioConversation, SFXGame_classes.h LE1). The stage's nine placements are its whole table of who stands
// where: BioStage.PlaceActors (exe 0xc93b60) writes everybody it places into it, GetActorOnNode (0xc8d900) reads it, EndConversation (0xc8d3f0) clears it
constexpr size_t Conversation_Stage = 0x0214;
static_assert(Conversation_Stage == Conversation_KismetStart + 0x10, "SDK LE1 BioConversation m_stage");
constexpr size_t SeqEvent_ActivationTime = 0x010C;
constexpr size_t SeqEvent_TriggerCount = 0x0110;
constexpr size_t SeqEvent_MaxTriggerCount = 0x0114;
constexpr size_t SeqEvent_ReTriggerDelay = 0x0118;
constexpr size_t SeqEvent_Flags        = 0x0120;
constexpr uint32_t SeqEvent_bEnabled   = 0x00000001;
constexpr size_t SeqEvent_WhoTriggers  = 0x0125;           // byte
constexpr size_t SeqEventUsed_InteractDistance = 0x0160;   // float (USeqEvent_Used)
constexpr size_t SeqEventUsed_Flags    = 0x0164;
constexpr uint32_t SeqEventUsed_bAimToInteract = 0x00000001;
constexpr size_t Sequence_Flags        = 0x0190;           // USequence
constexpr uint32_t Sequence_bEnabled   = 0x00000002;
// v0.19.15 (P7-5: hub uses sorted as story at a sub-sequence or a remote event): following a chain into a
// sub-sequence (its input links lead to the SeqEvent_SequenceActivated inside) and to remote events (LE1 SDK)
constexpr size_t SeqInputLink_LinkedOp = 0x0018;           // USequenceOp* (FSeqOpInputLink)
constexpr size_t SeqActRemote_EventName = 0x0110;          // FName (USeqAct_ActivateRemoteEvent)
constexpr size_t SeqEvtRemote_EventName = 0x0138;          // FName (USeqEvent_RemoteEvent)
static_assert(SeqInputLink_LinkedOp + 0x10 == SeqInputLink_Flags, "LinkedOp, QueuedActivations, ActivateDelay, flags (LE1)");
// v0.20.0 (Track 3 item 10 for ME1): squad talents the character screen's way (BioSFHandler_CharacterRecord works on
// pawn.m_oBehavior.m_Talents; RESEARCH_LE1.md lead). SFXGame_classes.h / SFXGame_structs.h / Engine_classes.h (LE1).
constexpr size_t PawnBehavior_Talents = 0x0434;            // UBioTalentContainer* m_Talents (UBioPawnBehavior)
constexpr size_t EpicBehavior_PawnAttributes = 0x0310;     // UBioAttributesEpicPawn* m_PawnAttributes (UBioEpicPawnBehavior)
constexpr size_t PartyAttributes_TalentPoints = 0x10DC;    // int m_TalentPoints (UBioAttributesPawnParty): the unspent points
constexpr size_t TalentContainer_SpecArray = 0x006C;       // TArray<FBioTalentSpecification> m_TalentSpecArray (UBioTalentContainer)
constexpr size_t TalentContainer_Flags = 0x00B0;
constexpr uint32_t TalentContainer_bIsLevelUpInProgress = 0x00000001;   // the character screen (or our BuyRank) has a level-up open
constexpr size_t TalentSpec_Stride = 0x004C;               // FBioTalentSpecification (pack 4, as FSeqVarLink; checked live: each m_Talent a BioTalent)
constexpr size_t TalentSpec_PrereqIDs = 0x0000;            // TArray<int> m_PrereqTalentIDArray
constexpr size_t TalentSpec_PrereqRanks = 0x0010;          // TArray<int> m_PrereqTalentRankArray
constexpr size_t TalentSpec_Talent = 0x0020;               // UBioTalent* m_Talent
constexpr size_t TalentSpec_MaxRank = 0x0028;              // int
constexpr size_t TalentSpec_VisualOrder = 0x0038;          // int
constexpr size_t TalentSpec_LocalizedName = 0x003C;        // strref
constexpr size_t TalentSpec_LocalizedDesc = 0x0040;        // strref m_LocalizedDesc (SDK SFXGame_structs.h FBioTalentSpecification; v0.21.36)
static_assert(TalentSpec_LocalizedDesc == TalentSpec_LocalizedName + 4, "FBioTalentSpecification desc after name (LE1)");
static_assert(TalentSpec_LocalizedName + 0x10 == TalentSpec_Stride, "the name, desc and two unlock strrefs end FBioTalentSpecification (LE1)");
// v0.20.2 (WORKLIST_2026-10-27b item 1): GetTalentLevelUpIndex refused every ID in game (no script calls it), so the buy finds
// the level-up index in GetStaticLevelUpTalentData's list, the one the game's character screen numbers its rows by.
constexpr size_t TalentStatic_Stride = 0x001C;             // FBioTalentStaticData (pack 4: an FString then three ints)
constexpr size_t TalentStatic_Name = 0x0010;               // int m_TalentName (strref; the spec's m_LocalizedName)
constexpr size_t TalentStatic_MaxRank = 0x0018;            // int m_MaxRank
static_assert(TalentStatic_MaxRank + 4 == TalentStatic_Stride, "m_MaxRank ends FBioTalentStaticData (LE1)");
// v0.20.3 (WORKLIST_2026-10-27c item 1): outside the character screen the static list came back empty (-1 rows), so the buy also
// reads GetTalentDebugData's rows (the spec array's talents by ID, simple talents from simpleTalentStartIndex on).
constexpr size_t TalentContainer_Target = 0x008C;          // ABioPawn* m_Target (logged only)
constexpr size_t TalentDebug_Stride = 0x000C;              // FBioTalentDebugData: int m_ID, m_Rank, m_Name
constexpr size_t TalentDebug_ID = 0x0000;
// v0.20.4 (WORKLIST_2026-10-28 item 1): every level-up native refused outside the character screen (000448), so a buy with no
// level-up row raises the rank through ScaleTalentByIncrement (the game's own cheat path) and spends the point itself.
constexpr size_t TalentContainer_PointsSpent = 0x00AC;     // int m_TalentPointsSpent
static_assert(TalentContainer_PointsSpent + 4 == TalentContainer_Flags, "m_TalentPointsSpent just before the flags (LE1)");
static_assert(TalentContainer_Target + 8 + 0x18 == TalentContainer_Flags - 4, "m_Target, six config ints and m_TalentPointsSpent before the flags (LE1)");
// v0.21.403 (probes newshep / shepsheet; LExSDK LE1 SFXGame_classes.h / SFXGame_structs.h)
constexpr size_t PlayerAttributes_FaceCode = 0x1290;       // FString m_FaceCode (UBioAttributesPawnPlayer)
constexpr size_t PlayerAttributes_BonusID = 0x12A0;        // int m_SpecializationBonusID
constexpr size_t PlayerAttributes_Origin = 0x12B5;         // EBioPlayerCharacterBackgroundOrigin m_BackgroundOrigin (1 spacer, 2 colony, 3 earthborn)
constexpr size_t PlayerAttributes_Notoriety = 0x12B6;      // m_BackgroundNotoriety (1 survivor, 2 war hero, 3 ruthless)
constexpr size_t MorphFace_Features = 0x0080;              // TArray<FMorphFeature> m_aMorphFeatures (UBioMorphFace): FName, float
constexpr size_t MorphFace_Hair = 0x00B0;                  // USkeletalMesh* m_oHairMesh
constexpr size_t MorphFeature_Stride = 0x000C;
constexpr size_t Importer_StockBonus = 0x0060 + 0x0038;    // int m_stockPlayerCharacter.nBonusTalentID (UBioCharacterImporter)
constexpr size_t Importer_Flags = 0x0164;
constexpr uint32_t Importer_bOverride = 0x00000001;        // m_isPlayerOverrideInitialized
constexpr size_t BioSaveGame_PlaythroughID = 0x0264;       // int m_nPlaythroughID (UBioSaveGame)
constexpr size_t BioSaveGame_UpdateStart = 0x0270;         // float m_fUpdateStartTime
constexpr size_t BioSaveGame_PlayTime = 0x0274;            // float m_fPlaythroughTime
static_assert(PlayerAttributes_BonusID == PlayerAttributes_FaceCode + 0x10 && BioSaveGame_PlayTime == BioSaveGame_UpdateStart + 4, "SDK LE1 (newshep)");
constexpr size_t Talent_ID = 0x0080;                       // int m_nID (UBioTalent)
constexpr size_t Talent_Rank = 0x0084;                     // int m_nRank
constexpr size_t WorldInfo_Game = 0x0684;                  // AGameInfo* Game (AWorldInfo): ME1's BioSPGame (GetSimpleString)
// v0.20.1 (Track 3 item 1 for ME1): containers (BioArtPlaceable crates, lockers, safes) through the host. A container's
// treasure is generated into its behavior's own inventory at level load (BioArtPlaceableBehavior.BioRelateActors ->
// BioInventory.GenerateTreasure: random per game); the loot screen's "Take all" (BioSFHandler_Loot.HandleEvent 1) is
// playerInventory.SubsumeResources(loot, EventNotifier) + SubsumeItems(loot, TRUE) + Sort.
constexpr size_t BaseComponent_Owner = 0x0060;             // AActor* Owner (UBioBaseComponent)
constexpr size_t ActorBehavior_Inventory = 0x01C4;         // UBioInventory* m_oInventory (UBioActorBehavior)
constexpr size_t Inventory_Items = 0x006C;                 // TArray<UBioItem*> m_aItem (UBioInventory)
constexpr size_t Inventory_Credits = 0x00B8;               // int m_nResourceCredits
constexpr size_t Inventory_Grenades = 0x00BC;              // int m_nResourceGrenades
constexpr size_t Inventory_Medigel = 0x00C0;               // float m_fResourceMedigel
constexpr size_t Inventory_Salvage = 0x00C4;               // float m_fResourceSalvage (omni-gel)
constexpr size_t BioWorldInfo_EventNotifier = 0x0B8C;      // UBioEventNotifier* EventNotifier (ABioWorldInfo): the HUD ticker

// v0.20.23 (ME1 QA's 000599, hit reactions on copies): UBioPawnBehavior.PlayDamageAnim (script, from ProxyTakeDamage under
// BioPawn.TakeDamage) sets these; the anim tree's BioAnimNodeBlendByDamage plays them (SFXGame_classes.h LE1).
constexpr size_t PawnBehavior_DamageAnimDir = 0x0378;       // FVector m_vDamageAnimDir (the hit's momentum)
constexpr size_t PawnBehavior_DamageAnimMag = 0x0468;       // float m_fDamageAnimMag (0..1)
constexpr size_t PawnBehavior_Flags578 = 0x0578;
constexpr uint32_t PawnBehavior_bPlayDamageAnim = 0x00000020;   // m_bPlayDamageAnim in that word
// v0.20.26 (000612/000613: a possessed squadmate never drew its weapon): SFXGameModeBase.FireWeapon (the fire key) sets
// Controller.bFire and draws only an SFXPawn_Player's weapon; BioPawn.Tick fires a human-controlled pawn's weapon on bFire.
constexpr size_t Controller_bFire = 0x04A4;                  // byte bFire (AController, Engine_classes.h LE1)
// v0.21.47 (L3, me1-qa 001531: the client's squadmate copy on the host turned up to ~180 degrees at idle): AActor.DesiredRotation
// (Engine_classes.h LE1 AActor 0x0180, after RotationRate 0x0174) and AController.Focus (AController 0x0404, AActor*)
constexpr size_t Actor_DesiredRotation = 0x0180;
constexpr size_t Controller_Focus      = 0x0404;
constexpr size_t Controller_ForcedRotation = 0x037C;         // N1: FRotator (AController, Engine_classes.h LE1); all zero = none
static_assert(Controller_ForcedRotation + 0x88 == Controller_Focus, "SDK LE1 Controller.ForcedRotation");
// v0.21.48 (L3, me1-qa 001534: the copy's actor yaw held still, yet its body still looked away): BioPawn.m_vAimDirection (SFXGame_classes.h
// LE1 ABioPawn 0x0760, FVector; default (1, 0, 0) in SFXGame.txt #6348). BioPlayerController.PlayerWalking.PlayerMoveCombat sets it to
// Vector(Rotation) for the player's pawn only (SFXGame.txt line 153734), so a puppet copy aims wherever it was left
constexpr size_t BioPawn_AimDirection  = 0x0760;
// v0.21.51 (L3, me1-qa 001546: twitches held, but the copy's torso and head stayed turned ~right, CB_IdleRight w0.37): UBioAnimNodeBlendByAim
// (SFXGame_classes.h LE1; the henchman tree's standing/crouching gun-aim nodes, BIOG_Hench_O BioAnimNodeBlendByAim_*)
constexpr size_t BlendByAim_TimeToUpdate = 0x0148;           // float m_fTimeToUpdate
constexpr size_t BlendByAim_Yaw          = 0x014C;           // float m_fYaw
constexpr size_t BlendByAim_Pitch        = 0x0150;           // float m_fPitch
constexpr size_t BlendByAim_TargetYaw    = 0x0154;           // float m_fTargetYaw
static_assert(BlendByAim_TimeToUpdate == 0x148 && BlendByAim_Yaw == 0x14C && BlendByAim_Pitch == 0x150 && BlendByAim_TargetYaw == 0x154,
              "SDK LE1 UBioAnimNodeBlendByAim");
static_assert(BioPawn_AimDirection == 0x0760, "SDK LE1 BioPawn.m_vAimDirection");
static_assert(Actor_DesiredRotation == 0x0180 && Controller_Focus == 0x0404, "SDK LE1 Actor.DesiredRotation, Controller.Focus");
// v0.21.136 (K2): AController.FocalPosition, an FBasedPosition at 0x2EC (Position 0x00, CachedTransPosition 0x24, Base 0x30; Engine_classes.h /
// Engine_structs.h LE1): an AI pawn's aim point when it has no Focus
constexpr size_t Controller_FocalPosition = 0x02EC;
constexpr size_t BasedPos_Position = 0x00, BasedPos_CachedTrans = 0x24, BasedPos_Base = 0x30;
static_assert(Controller_FocalPosition == 0x2EC && BasedPos_Base == 0x30, "SDK LE1 Controller.FocalPosition / FBasedPosition");
constexpr size_t PawnBehavior_ActionState = 0x0344;         // byte m_eCurrentActionState (UBioEpicPawnBehavior; 1 = weapon drawn)

// v0.20.94: the command HUD's squad columns (UBioSFHandler_HUD, LExSDK LE1 SFXGame_classes.h; HandleEvent command 3 in
// E:\ME LE 1 Dump\SFXGame.txt #20769 reads these after SiftPlayerSquad)
constexpr size_t Hud_MappablePowersPawn0 = 0x00AC;          // TArray<int> m_lstMappablePowersPawn0 (Shepard's column)
constexpr size_t Hud_MappablePowersPawn1 = 0x00BC;          // TArray<int> (column 1: m_nHench1Index)
constexpr size_t Hud_MappablePowersPawn2 = 0x00CC;          // TArray<int> (column 2: m_nHench2Index)
constexpr size_t Hud_MappedPowers = 0x009C;                 // TArray<FCustomMappingDisplayInfo> m_lstMappedPowers (v0.21.206)
constexpr size_t BioWorldInfo_PowerManager = 0x0BBC;        // UBioPowerManager* m_oPowerManager (ABioWorldInfo)
constexpr size_t Hud_PlayerSquad = 0x00E8;                  // ABioPlayerSquad* m_oPlayerSquad
constexpr size_t Hud_ShepardIndex = 0x010C;                 // int m_nShepardIndex
constexpr size_t Hud_Hench1Index = 0x0110;                  // int m_nHench1Index
constexpr size_t Hud_Hench2Index = 0x0114;                  // int m_nHench2Index
// v0.21.219: BioSFHandler_HUD's natives by image RVA (MassEffect1.exe 2.0.0.48602, the dumped image): UpdateSquadStatusWidgets
// reads the three indices above straight from the object (+0xb14711/+0xb14a3a/+0xb150a5); SiftPlayerSquad writes them. Neither is
// called directly (no E8/E9 to them in .text): only through vtables (two copies of each pointer, Sift's 8 bytes before Update's).
// v0.21.218 took the slot as 0x740; on the live BioSFHandler_PCHUD that slot is a bool getter (+0x1a64e0, me1-qa 002651), so the
// probe finds the slot by the pointer and hooks the function itself (v0.21.220: HudArcLE1, a client's big arc).
constexpr uintptr_t RVA_HudSiftPlayerSquad = 0xB0F940;
constexpr uintptr_t RVA_HudUpdateSquadStatusWidgets = 0xB14590;
// v0.21.232 (K2: co-op squadmates don't aim up/down on other screens): BioAnimNodeBlendByAim's natives by image RVA (MassEffect1.exe
// 2.0.0.48602; me1-qa 002795: Default__BioAnimNodeBlendByAim's vtable at RVA 0x12da4c0, its own slots [0] [96] [99] [123]-[127]).
// Slot 99 (+0xc062b0, its TickAnim) first calls the aim update (+0xc00be0, from +0xc062d2), then sets the 9 children's weights from
// m_fYaw / YawTwistLimitDegrees and m_fPitch / PitchLimitDegrees (Up-* rows for a pitch above 0, Down-* below). The update aims along
// the pawn's m_vAimDirection only when the pawn's vtable[99] says so (the player's Shepard, and a copy naming our PlayerController);
// an AI henchman aims at its behaviour's target when its Controller's Focus is that target, else along its own Rotation, which
// gives m_fPitch 0 every tick (+0xc0113b..+0xc01162: pitch = Rotator(dir).Pitch - Rotation.Pitch). Hence 001827's level gun.
constexpr uintptr_t RVA_BlendByAimTickAnim  = 0xC062B0;
constexpr uintptr_t RVA_BlendByAimUpdateAim = 0xC00BE0;
constexpr uintptr_t RVA_BlendByAimUpdateCall = 0xC062D2;    // E8 rel32 -> RVA_BlendByAimUpdateAim
constexpr int VTable_BlendByAimTickAnim = 99;
constexpr size_t BlendByAim_PitchLimitDegrees = 0x0128;     // float PitchLimitDegrees (default 70)
static_assert(BlendByAim_PitchLimitDegrees == 0x128, "SDK LE1 UBioAnimNodeBlendByAim.PitchLimitDegrees");
static_assert(Hud_MappablePowersPawn1 == Hud_MappablePowersPawn0 + 0x10 && Hud_MappablePowersPawn2 == Hud_MappablePowersPawn0 + 0x20 &&
              Hud_Hench1Index == Hud_ShepardIndex + 4 && Hud_Hench2Index == Hud_ShepardIndex + 8, "SDK LE1 UBioSFHandler_HUD");

// v0.20.105 (D2, the Mako gunner seat; probe `mako`): LExSDK LE1 SFXGame_classes.h ABioVehicleBase / UBioVehicleBehaviorBase /
// ABioPlayerController, SFXGame_structs.h FBioVehicleWeaponInfo. The cannon fires on BioPlayerController.bFireCannon
// (SFXGameModeVehicle.FireCannon, E:\ME LE 1 Dump\SFXGame.txt #26785); the machine gun on Controller.bFire.
constexpr size_t Vehicle_Behavior = 0x0820;                 // UBioVehicleBehaviorBase* m_oBehavior (ABioVehicleBase)
constexpr size_t VehBehavior_WeaponInfo = 0x034C;           // TArray<FBioVehicleWeaponInfo> m_aVehicleWeaponInfo
constexpr size_t VehBehavior_CurrentZoomTurret = 0x03D0;    // int m_nCurrentZoomTurret
constexpr size_t VehBehavior_Flags = 0x03DC;                // m_bWeaponsEnabled 0x1, ...
constexpr size_t VehWeaponInfo_Stride = 0x0018;             // oVehicleWeaponPtr 0x0, nTurretIndex 0x8, yaw/pitch half angles 0xC/0x10, bClampToTurret 0x14
constexpr size_t VehWeaponInfo_Weapon = 0x0000;
constexpr size_t VehWeaponInfo_TurretIndex = 0x0008;
constexpr size_t VehWeaponInfo_YawHalfDeg = 0x000C;
constexpr size_t VehWeaponInfo_PitchHalfDeg = 0x0010;
constexpr uint32_t BioPC_bStorming = 0x00000002;            // v0.21.39: bStorming in BioPC_Flags0BB0 (SDK LE1 SFXGame_classes.h ABioPlayerController)
constexpr size_t BioPawn_CombatGroundSpeed = 0x0A04;        // v0.21.39: float (ABioPawn, SDK LE1 SFXGame_classes.h)
constexpr size_t BioPawn_StormSpeed = 0x0A14;               // float
constexpr size_t BioPawn_CombatStormSpeed = 0x0A18;         // float
static_assert(BioPawn_StormSpeed == BioPawn_CombatGroundSpeed + 0x10 && BioPawn_CombatStormSpeed == BioPawn_StormSpeed + 4, "SDK LE1 ABioPawn speeds");
constexpr size_t BioPC_WantsToStorm = 0x0BB7;               // v0.21.32: byte bWantsToStorm (ABioPlayerController; SFXGameModeDefault.StormOn sets it)
constexpr size_t BioPC_FireCannon = 0x0BB4;                 // byte bFireCannon (ABioPlayerController)
constexpr size_t BioPC_Flags0BB0 = 0x0BB0;                  // ABioPlayerController bitfield word (bToggledWalk 0x1 ...)
constexpr size_t SeqVarName_NameValue = 0x0090;             // v0.21.381: USeqVar_Name.NameValue (FName; SDK LE1 Engine_classes.h)
constexpr uint32_t BioPC_bIsStoppedForConv = 0x00000400;    // v0.21.381: m_bIsStoppedForConv in that word (SDK LE1 SFXGame_classes.h; ABioPawn::TickMoveControl 0xaa14d8 skips walking on it)
constexpr size_t BioPawn_TalkFlags = 0x0A3C;                // v0.21.381: ABioPawn word with m_bInConversation 0x04000000 (logged only)
constexpr size_t PlayerController_IgnoreMoveInput = 0x07B5; // v0.21.381: byte bIgnoreMoveInput (APlayerController, a count; logged only)
constexpr uint32_t BioPC_bCameraRelativeVehicleSteering = 0x00002000;   // bUseCameraRelativeVehicleSteering in that word
static_assert(BioPC_FireCannon == BioPC_Flags0BB0 + 4, "SDK LE1 ABioPlayerController 0x0BB0/0x0BB4");
static_assert(VehBehavior_CurrentZoomTurret == VehBehavior_WeaponInfo + 0x84 && VehWeaponInfo_PitchHalfDeg + 8 == VehWeaponInfo_Stride,
              "SDK LE1 UBioVehicleBehaviorBase / FBioVehicleWeaponInfo");

#pragma pack(push, 4)

struct FNameRaw { uint32_t Index; int32_t Number; };       // Offset:29 | Chunk:3, Number (same in all three games)
struct FVectorRaw { float X, Y, Z; };
struct FRotatorRaw { int32_t Pitch, Yaw, Roll; };
struct FStringRaw { wchar_t* Data; int32_t Count; int32_t Max; };
struct TArrayRaw { void* Data; int32_t Count; int32_t Max; };
constexpr size_t Actor_Attached = 0x00D0;   // v0.21.253: AActor.Attached (TArray<AActor*>, SDK LE1 Engine_classes.h AActor 0x00D0)
static_assert(Actor_Attached < Actor_Base, "LE1 AActor.Attached before Base");

// --- v0.20.115 (galaxy-map line, the user's request 11 Nov ~16:25): SFXGameModeGalaxy / BioCameraBehaviorGalaxy ---------
// (LExSDK LE1 SFXGame_classes.h; E:\ME LE 1 Dump\SFXGame.txt #10253-#10325, #26556). ME1 reads game mode 9 (Galaxy) while
// the map is open (8 Nov host log 19:58:44). The camera behaviour holds the selection; the names come from its Bio2DA tables
// (BIOG_2DA_UNC_GalaxyMap_X columns Label, Name, System, Cluster).
constexpr int    GameMode_Galaxy = 9;
struct GuiHandleInputEvent { uint8_t Event; uint8_t pad[3]; float fValue; };   // BioSFHandler.HandleInputEvent(BioGuiEvents, optional float) (Engine.txt #8356-8358; v0.21.40)
constexpr size_t GameModeGalaxy_GalaxyCam = 0x00D0;           // UBioCameraBehaviorGalaxy*
constexpr size_t GalaxyCam_ScaleformObjects = 0x017C;        // TArray<AActor*> (v0.20.121: the drawn objects)
constexpr size_t GalaxyCam_DynamicObjects = 0x019C;          // TArray<AActor*>
constexpr size_t GalaxyCam_CrossHairObject = 0x01E4;         // AActor* m_pCrossHairObject (v0.20.124: galaxy seek)
constexpr size_t GalaxyCam_SelectedObject = 0x01F4;           // AActor* m_pSelectedObject
constexpr size_t GalaxyCam_SelectedCluster = 0x01FC;          // AActor*
constexpr size_t GalaxyCam_SelectedSystem = 0x0204;           // AActor*
constexpr size_t GalaxyCam_SelectedPlanet = 0x020C;           // AActor*
constexpr size_t GalaxyCam_ClusterTable = 0x021C;             // UBio2DA*
constexpr size_t GalaxyCam_SystemTable = 0x0224;              // UBio2DA*
constexpr size_t GalaxyCam_PlanetTable = 0x022C;              // UBio2DA*
constexpr size_t GalaxyCam_MapTable = 0x0234;                 // UBio2DA*
constexpr size_t GalaxyCam_CurrentState = 0x0254;             // int m_nCurrentState
constexpr size_t GalaxyCam_PlanetMap = 0x026C;                // int m_nPlanetMap
constexpr size_t GalaxyCam_ExitMap = 0x0274;                  // int m_nExitMap
constexpr size_t GalaxyCam_ActiveWorld = 0x0278;              // int m_nActiveWorld
constexpr size_t GalaxyCam_ScanRange = 0x027C;                // int m_nScanRange
constexpr size_t GalaxyCam_HighlightWorld = 0x0280;           // int m_nHighlightWorld
constexpr size_t GalaxyCam_Flags = 0x02A0;                    // bits: 1 TransitionDown, 2 FirstStage, 4 PlanetUsable, 8 Paused
constexpr size_t GalaxyHandler_CursorDeltaX = 0x00A8;        // float m_fCursorDeltaX (BioSFHandler_GalaxyMap; v0.20.123 probe)
constexpr size_t GalaxyHandler_CursorDeltaY = 0x00AC;        // float m_fCursorDeltaY
constexpr size_t GalaxyHandler_LeftStickX = 0x00B0;          // float m_fLeftStickX
constexpr size_t GalaxyHandler_LeftStickY = 0x00B4;          // float m_fLeftStickY
constexpr size_t GalaxyHandler_Flags = 0x00B8;               // BioSFHandler_GalaxyMap bits: 1 m_bClosingPlanet, 2 m_bWaitingForMsgBox, 4 m_bInPlanetPanel
constexpr size_t SeqObj_ObjComment = 0x0060;                 // TArray<FString> m_aObjComment (USequenceObject, LExSDK LE1 Engine_classes.h)
constexpr size_t Bio2DANumbered_RowNumbers = 0x01D0;        // TArray<int> m_lstRowNumbers (UBio2DANumberedRows, LExSDK LE1 Engine_classes.h)
static_assert(GalaxyCam_SelectedPlanet + 0x10 == GalaxyCam_ClusterTable && GalaxyCam_ActiveWorld + 0x28 == GalaxyCam_Flags,
              "BioCameraBehaviorGalaxy layout (LE1)");

namespace Parms {
struct GetMapName { uint32_t bIncludePrefix; FStringRaw ReturnValue; };            // AWorldInfo_execGetMapName_Parms
static_assert(offsetof(GetMapName, ReturnValue) == 0x04, "GetMapName layout");
struct GetBioGamerProfile { void* ReturnValue; };                                   // ABioWorldInfo_execGetBioGamerProfile_Parms
static_assert(sizeof(GetBioGamerProfile) == 0x08, "GetBioGamerProfile layout");
struct ConsoleCommand { FStringRaw Command; uint32_t bWriteToLog; FStringRaw ReturnValue; };   // APlayerController_execConsoleCommand_Parms
static_assert(offsetof(ConsoleCommand, ReturnValue) == 0x14, "ConsoleCommand layout");
struct BoolParm { uint32_t bValue; };                                               // IgnoreMoveInput / IgnoreLookInput
struct GetViewTarget { void* ReturnValue; };
// APlayerController_execSetViewTarget_Parms: NewViewTarget, then FViewTargetTransitionParams (0x0C in LE1:
// BlendTime, BlendExp, BlendFunction; LE3's has bSkipCameraReset too and is 0x10).
struct SetViewTarget { void* NewViewTarget; float BlendTime; float BlendExp; uint8_t BlendFunction; uint8_t pad[3]; };
static_assert(sizeof(SetViewTarget) == 0x14, "SetViewTarget layout (LE1)");
struct Possess { void* aPawn; uint32_t bVehicleTransition; };                       // A(Player)Controller_eventPossess_Parms
static_assert(offsetof(Possess, bVehicleTransition) == 0x08, "Possess layout");
struct SetCurrentWeapon { void* DesiredWeapon; };                                   // AInventoryManager_execSetCurrentWeapon_Parms
// v0.16.4 ME1 Stage 1 probes
struct SetLocation { FVectorRaw NewLocation; uint32_t ReturnValue; };              // AActor_execSetLocation_Parms
static_assert(offsetof(SetLocation, ReturnValue) == 0x0C, "SetLocation layout (LE1)");
struct FloatReturn { float ReturnValue; };                                          // BioEpicPawnBehavior.GetCurrentHealth / GetMaxHealth
struct AiModeDelay { float fDelaySeconds; uint32_t ReturnValue; };   // ABioAiController_execExploreMode_Parms / ReadyMode (v0.21.81)
static_assert(offsetof(AiModeDelay, ReturnValue) == 0x04, "BioAiController.ExploreMode layout (LE1)");
struct GotoState {FNameRaw NewState; FNameRaw Label; uint32_t bForceEvents; uint32_t bKeepStack; };   // UObject_execGotoState_Parms (v0.21.75)
static_assert(sizeof(GotoState) == 0x18, "Object.GotoState layout (LE1)");
struct NameReturn { FNameRaw ReturnValue; };                                        // Object.GetStateName
// UBioSaveGame_execLoadMostRecentSaveRecord_Parms: the newest save of a character (career folder name).
struct LoadMostRecentSaveRecord { FStringRaw sCharacterID; uint8_t ReturnValue; uint8_t pad[3]; };
static_assert(offsetof(LoadMostRecentSaveRecord, ReturnValue) == 0x10, "LoadMostRecentSaveRecord layout");
// v0.21.403: UBioCharacterImporter's calls, as BioSFHandler_NewCharacter makes them (SDK LE1 SFXGame_f_structs.h)
struct GetCharacterImporter { void* ReturnValue; };   // UBioCharacterImporter*
struct InitializePlayerOverrideInfo { FStringRaw Label; uint8_t gender; uint8_t p0[3]; FStringRaw PlayerName; uint8_t Origin; uint8_t Notoriety; uint8_t p1[2];
                                      void* Morph; int32_t nBonusTalentID; FStringRaw FaceCode; };
static_assert(offsetof(InitializePlayerOverrideInfo, PlayerName) == 0x14 && offsetof(InitializePlayerOverrideInfo, Origin) == 0x24 &&
              offsetof(InitializePlayerOverrideInfo, Morph) == 0x28 && offsetof(InitializePlayerOverrideInfo, FaceCode) == 0x34, "InitializePlayerOverrideInfo layout (LE1)");
// v0.21.402: UBioSaveGame_execAutoSave_Parms / execIsAutoSaveComplete_Parms (SDK LE1 SFXGame_f_structs.h)
struct BioAutoSave { uint32_t bForceSave; uint32_t bShowSavingGui; uint32_t ReturnValue; };
static_assert(sizeof(BioAutoSave) == 0xC && offsetof(BioAutoSave, ReturnValue) == 0x8, "BioSaveGame.AutoSave layout (LE1)");
struct IsAutoSaveComplete { uint32_t ReturnValue; };
// v0.21.248: UBioSaveGame_execNewCharacterProfile_Parms (SDK LE1 SFXGame_f_structs.h): a new career id, as StartNewGameEx takes one
struct NewCharacterProfile { FStringRaw sCharacterName; FStringRaw ReturnValue; };
static_assert(offsetof(NewCharacterProfile, ReturnValue) == 0x10 && sizeof(NewCharacterProfile) == 0x20, "NewCharacterProfile layout (LE1)");
// v0.20.19 (000549): UBioSaveGame_execGetSaveRecords_Parms (the Load Game screen's list; out array engine-allocated, kept)
struct GetSaveRecords { TArrayRaw Records; FStringRaw sCharacterID; uint32_t i_bShowAllSaveGames; uint32_t i_bHideAutoSave;
                        int32_t i_nSortById; uint32_t ReturnValue; };
static_assert(offsetof(GetSaveRecords, sCharacterID) == 0x10 && offsetof(GetSaveRecords, ReturnValue) == 0x2C, "GetSaveRecords layout");
// v0.20.87 (the 8 Nov session's problem 3: ME1 lists saves at start-up, so a host save written later isn't loadable):
// USFXEngine_execGetSaveRecordByFilename_Parms (LExSDK LE1 SFXGame_f_structs.h: Filename 0x0, FSFXSaveRecord 0x10 (0xA7, padded
// 0xA8), ReturnValue 0xB8); ScanSaveData has no parms. The out record's strings are engine-allocated (left alone).
// v0.20.90 (the 8 Nov session's problem 2, research): USFXGameModeManager_eventEnableMode_Parms (LExSDK LE1: Mode 0x0, the optional
// FName ModeSpecifier 0x4). ME1's PC command menu (the power wheel, PC_EnterCommandMenu = LeftShift by default) is mode 4.
struct EnableMode { uint8_t Mode; uint8_t pad[3]; FNameRaw ModeSpecifier; };
static_assert(offsetof(EnableMode, ModeSpecifier) == 0x04, "EnableMode layout (LE1)");
struct GetSaveRecordByFilename { FStringRaw Filename; uint8_t SaveRecord[0xA8]; uint32_t ReturnValue; };
static_assert(offsetof(GetSaveRecordByFilename, ReturnValue) == 0xB8, "GetSaveRecordByFilename layout (LE1)");
// v0.16.5: UBioActorBehavior_execAbilityEnable_Parms (returns an int: a counter?); BioPlayerController SquadOrderUsePower
// (Name, Pawn; no target: the caster's behavior m_oCurrentTarget); BioGlobalVariableTable.GetBool.
struct AbilityEnable { uint32_t bEnable; uint8_t eEnableType; uint8_t pad[3]; FNameRaw nmSubType; int32_t ReturnValue; };
static_assert(offsetof(AbilityEnable, nmSubType) == 0x08 && offsetof(AbilityEnable, ReturnValue) == 0x10, "AbilityEnable layout");
struct SquadOrderUsePower { FNameRaw nmPower; void* pPawn; };
static_assert(offsetof(SquadOrderUsePower, pPawn) == 0x08 && sizeof(SquadOrderUsePower) == 0x10, "SquadOrderUsePower layout (LE1)");
struct PlotGetBool { int32_t nIndex; uint32_t ReturnValue; };
// v0.16.6: BioAiController.ChangeAI(class NewAIClass, optional bool bCacheOldController) (locals follow; ProcessEvent
// allocates them) / RestoreAI() / PauseController() / UnPauseController() / IsControllerPaused() (event, bool).
struct ChangeAI { void* NewAIClass; uint32_t bCacheOldController; };
static_assert(offsetof(ChangeAI, bCacheOldController) == 0x08, "ChangeAI layout (LE1)");
struct BoolReturn { uint32_t ReturnValue; };
// v0.21.226: SkeletalMeshComponent.GetBoneName / GetBoneLocation (SDK LE1 Engine_f_structs.h; probe `bones`)
struct GetBoneName { int32_t BoneIndex; FNameRaw ReturnValue; };
static_assert(offsetof(GetBoneName, ReturnValue) == 4 && sizeof(GetBoneName) == 12, "SkeletalMeshComponent.GetBoneName layout (LE1)");
struct GetBoneLocation { FNameRaw BoneName; int32_t Space; FVectorRaw ReturnValue; };
static_assert(offsetof(GetBoneLocation, Space) == 8 && offsetof(GetBoneLocation, ReturnValue) == 0xC && sizeof(GetBoneLocation) == 0x18,
              "SkeletalMeshComponent.GetBoneLocation layout (LE1)");
struct WakeRigidBody { FNameRaw BoneName; };                // v0.21.227: PrimitiveComponent.WakeRigidBody (optional; None = all)
struct ForceUpdate { uint32_t bTransformOnly; };             // v0.21.227: ActorComponent.ForceUpdate
struct FeignDeath { uint32_t B; uint32_t bForceState; };   // v0.21.224: UBioPawnBehavior_eventFeignDeath_Parms (SDK LE1 SFXGame_f_structs.h)
static_assert(sizeof(FeignDeath) == 8, "BioPawnBehavior.FeignDeath layout (LE1)");
struct NoParms { uint8_t unused; };
struct GrenadeTargetPoint { FVectorRaw vTarget; };                                  // v0.21.318: ABioGrenadeProjectile_execSetTargetPoint_Parms
struct GrenadeVisualImpact { FVectorRaw vPosition, vHitNormal, vDirection; void* ReturnValue; };   // UBioVISGrenade_execApplyGrenadeVisualImpact_Parms
static_assert(offsetof(GrenadeVisualImpact, ReturnValue) == 0x24, "ApplyGrenadeVisualImpact layout (LE1)");
// v0.16.7: BioBaseSquad.SetSquadLeader(Pawn) (native; BioPlayerSquad's Leader_Changed swaps the PlayerController onto the
// new leader through its spare controller; BioSeqAct_SetPlayerControlling uses it).
struct SetSquadLeader { void* pPawn; uint32_t ReturnValue; };
static_assert(offsetof(SetSquadLeader, ReturnValue) == 0x08, "SetSquadLeader layout (LE1)");
// v0.16.8: Pawn.IsHostile(Other) (native), Controller.IsInCombat(optional bForceCheck) (event), BioActorBehavior.GetTarget /
// BioAiController.GetTarget (object return), BioAiController.AddUsePower (the UsePower cheat's path for non-squad pawns).
struct IsHostile { void* Other; uint32_t ReturnValue; };
static_assert(offsetof(IsHostile, ReturnValue) == 0x08, "IsHostile layout (LE1)");
struct IsInCombat { uint32_t bForceCheck; uint32_t ReturnValue; };
static_assert(offsetof(IsInCombat, ReturnValue) == 0x04, "IsInCombat layout (LE1)");
struct ObjectReturn { void* ReturnValue; };
struct AddUsePower { FNameRaw nmPower; void* oTarget; uint32_t bOrderedByPlayer; float fTimeOut; FVectorRaw vTarget; void* ReturnValue; };
static_assert(offsetof(AddUsePower, oTarget) == 0x08 && offsetof(AddUsePower, bOrderedByPlayer) == 0x10 && offsetof(AddUsePower, fTimeOut) == 0x14 &&
              offsetof(AddUsePower, vTarget) == 0x18 && offsetof(AddUsePower, ReturnValue) == 0x24, "AddUsePower layout (LE1)");
// v0.20.6: ABioBaseSquad_eventOnMemberCasting_Parms (SFXGame_f_structs.h; called natively only: SFXGame.txt #2685/#16661)
struct OnMemberCasting { void* oMember; void* oTarget; FNameRaw nmPower; };
static_assert(offsetof(OnMemberCasting, oTarget) == 0x08 && offsetof(OnMemberCasting, nmPower) == 0x10, "OnMemberCasting layout (LE1)");
// v0.20.9: UBioPowerScript_eventStartPhase_Parms (SFXGame_f_structs.h; native-called; ePhase 1 = BIO_POWER_CASTING, 2 = RELEASE)
struct StartPhase { uint8_t ePhase; void* oCaster; float fDuration; uint32_t ReturnValue; };
static_assert(offsetof(StartPhase, oCaster) == 0x04 && offsetof(StartPhase, fDuration) == 0x0C && offsetof(StartPhase, ReturnValue) == 0x10, "StartPhase layout (LE1)");
// v0.20.12: UBioPowerScript_eventOnImpact_Parms (SFXGame_f_structs.h; a buff's OnImpact acts only when oImpacted == oCaster)
struct ClearTimer { FNameRaw inTimerFunc; void* inObj; };   // v0.21.259: AActor_execClearTimer_Parms (SDK LE1 Engine_f_structs.h)
static_assert(sizeof(ClearTimer) == 0x10, "ClearTimer layout (LE1)");
struct OnImpact { void* oCaster; float fCasterStability; void* oImpacted; int32_t nPreviouslyImpacted; uint32_t ReturnValue; };
static_assert(offsetof(OnImpact, oImpacted) == 0x0C && offsetof(OnImpact, nPreviouslyImpacted) == 0x14 && offsetof(OnImpact, ReturnValue) == 0x18, "OnImpact layout (LE1)");
// v0.19.0 co-op loop (Engine_f_structs.h / SFXGame_f_structs.h, LE1)
struct SetRotation { FRotatorRaw NewRotation; uint32_t ReturnValue; };             // AActor_execSetRotation_Parms
struct SetBaseRotation { FRotatorRaw NewRotation; };   // v0.21.160: ASFXPlayerCamera_execSetBaseRotation_Parms (SDK LE1 SFXGame_f_structs.h)
static_assert(sizeof(SetBaseRotation) == 0x0C, "SFXPlayerCamera.SetBaseRotation layout (LE1)");
static_assert(offsetof(SetRotation, ReturnValue) == 0x0C, "SetRotation layout (LE1)");
struct SetHidden { uint32_t bNewHidden; };
struct SetCollision { uint32_t bNewColActors; uint32_t bNewBlockActors; uint32_t bNewIgnoreEncroachers; };
struct SetSkeletalMesh { void* NewMesh; uint32_t bKeepSpaceBases; uint32_t InbAlwaysUseInstanceWeights; };   // v0.20.39
struct MeshSetMaterial { int32_t ElementIndex; void* NewMaterial; };                                                // MeshComponent (pack 4)
struct SetLightingChannels { uint32_t Channels; };                                                              // PrimitiveComponent
static_assert(offsetof(MeshSetMaterial, NewMaterial) == 4 && sizeof(SetSkeletalMesh) == 16, "LE1 mesh parms (pack 4)");
struct SetLightEnvironment { void* NewLightEnvironment; };                                                      // v0.20.40, PrimitiveComponent
struct ComponentForceUpdate { uint32_t bTransformOnly; };                                                       // ActorComponent.ForceUpdate
struct ForceUpdateComponents { uint32_t bCollisionUpdate; uint32_t bTransformOnly; };                           // Actor
struct DoStasis { void* Touched; uint32_t bTouched; };                                                         // v0.21.216, BioTriggerStream (SFXGame_f_structs.h)
static_assert(sizeof(DoStasis) == 0xC, "LE1 BioTriggerStream.DoStasis parms");
struct ActorComponentParm { void* Component; };                                                                 // v0.20.42, Actor.Attach/Detach/ReattachComponent
struct FTraceHitInfoRaw { uint8_t bytes[0x28]; };                                  // Engine.Actor.TraceHitInfo (0x28)
// APawn_eventTakeDamage_Parms (LE1 adds pDamage at 0x5C; ME1 skips TakeDamage in game mode 6)
struct TakeDamage { float Damage; void* InstigatedBy; FVectorRaw HitLocation; FVectorRaw Momentum; void* DamageType; FTraceHitInfoRaw HitInfo;
                    void* DamageCauser; void* pDamage; };
static_assert(offsetof(TakeDamage, InstigatedBy) == 0x04 && offsetof(TakeDamage, DamageType) == 0x24 && offsetof(TakeDamage, HitInfo) == 0x2C &&
              offsetof(TakeDamage, DamageCauser) == 0x54 && offsetof(TakeDamage, pDamage) == 0x5C, "TakeDamage layout (LE1)");
struct PowerParameter { FNameRaw nmParameter; float ReturnValue; };   // UBioPower_execGetParameter_Parms
static_assert(offsetof(PowerParameter, ReturnValue) == 0x08, "BioPower.GetParameter layout (LE1)");
struct Resurrect { float PercentOfHealthRegained; uint32_t bIsInstantaneous; uint32_t ReturnValue; };   // ABioPawn_execResurrect_Parms (native final)
static_assert(offsetof(Resurrect, ReturnValue) == 0x08, "Resurrect layout (LE1)");
struct ShieldRegenerate { float fAmount; void* oShieldOwner; };                      // UBioShield_execRegenerate_Parms
static_assert(offsetof(ShieldRegenerate, oShieldOwner) == 0x04, "BioShield.Regenerate layout (LE1)");
struct FloatParm { float Value; };                                                  // BioEpicPawnBehavior.SetCurrentHealth
struct TwoInts { int32_t A; int32_t B; };                                           // BioEpicPawnBehavior.GetHealthAndShieldsCapacities (out, out)
struct IsAbleToSave { FStringRaw sReason; uint32_t ReturnValue; };                  // ABioWorldInfo_execIsAbleToSave_Parms
static_assert(offsetof(IsAbleToSave, ReturnValue) == 0x10, "IsAbleToSave layout (LE1)");
struct PlotSetBool { int32_t nIndex; uint32_t bValue; uint32_t bEvaluateAchievement; };   // UBioGlobalVariableTable_execSetBool_Parms
struct PlotSetInt { int32_t nIndex; int32_t nValue; };
struct PlotSetFloat { int32_t nIndex; float fValue; };
struct ConvReply { int32_t nReply; uint32_t ReturnValue; };                         // UBioConversation_execQueueReply_Parms
// ABioBaseSquad_execAddMember_Parms (v0.19.0: a squadmate handed back by a client's PlayerController may leave the squad)
struct SquadAddMember { void* Pawn; int32_t ReturnValue; };
static_assert(offsetof(SquadAddMember, ReturnValue) == 0x08, "BioBaseSquad.AddMember layout (LE1)");
static_assert(offsetof(ConvReply, ReturnValue) == 0x04, "QueueReply layout (LE1)");
// v0.19.0 voting: UBioConversation_execGetReplyParaphraseText/GetReplyText/GetReplyGUIStyle_Parms (index = the wheel's
// reply index, as QueueReply's; GUI style 4 = GUI_STYLE_ILLEGAL, a greyed-out reply)
struct ReplyParaphrase { int32_t nIndex; FStringRaw ReturnValue; };
static_assert(offsetof(ReplyParaphrase, ReturnValue) == 0x04, "GetReplyParaphraseText layout (LE1)");
struct ReplyText { int32_t nIndex; uint32_t bParse; FStringRaw ReturnValue; };
static_assert(offsetof(ReplyText, ReturnValue) == 0x08, "GetReplyText layout (LE1)");
struct ReplyStyle { int32_t nIndex; uint8_t ReturnValue; uint8_t pad[3]; };
static_assert(offsetof(ReplyStyle, ReturnValue) == 0x04, "GetReplyGUIStyle layout (LE1)");
struct ReplyCategory { int32_t nIndex; int32_t ReturnValue; };                     // v0.20.134: UBioConversation_execGetReplyCategory_Parms
static_assert(sizeof(ReplyCategory) == 0x08 && offsetof(ReplyCategory, ReturnValue) == 0x04, "GetReplyCategory layout (LE1)");
// UBioArtPlaceableBehavior_execSetState_Parms: doors' FSM ('Opened' / 'Closed')
struct ArtSetState { FNameRaw ToState; FNameRaw NamedTransition; uint32_t IgnoreTransition; uint32_t bRightNow; uint32_t bApplyVFX; uint32_t ReturnValue; };
static_assert(offsetof(ArtSetState, IgnoreTransition) == 0x10 && offsetof(ArtSetState, ReturnValue) == 0x1C, "SetState layout (LE1)");
// UBioArtPlaceableBehavior_execHasTransition_Parms (v0.20.56: why a door refuses a close)
struct ArtHasTransition { FNameRaw ToState; FNameRaw Transition; uint32_t ReturnValue; };
static_assert(offsetof(ArtHasTransition, Transition) == 0x08 && offsetof(ArtHasTransition, ReturnValue) == 0x10, "HasTransition layout (LE1)");
// ABioArtPlaceable_eventOnSkillGameSucceeded_Parms / _eventOnSkillGameCanceled_Parms (v0.20.77: `cooptest use <t> win|fail`)
struct SkillGameResult { void* oUsingPawn; };
// UBioArtPlaceableBehavior_eventOnArtPlaceableUsed_Parms (v0.20.76: the probe `cooptest use` on a placeable, as its native use)
struct ArtPlaceableUsed { void* User; FNameRaw ToState; };
static_assert(offsetof(ArtPlaceableUsed, ToState) == 0x08 && sizeof(ArtPlaceableUsed) == 0x10, "OnArtPlaceableUsed layout (LE1)");
// USequenceEvent_execCheckActivate_Parms (LE1: as LE2, return at 0x28)
struct CheckActivate { void* InOriginator; void* InInstigator; uint32_t bTest; TArrayRaw ActivateIndices; uint32_t bPushTop; uint32_t ReturnValue; };
static_assert(offsetof(CheckActivate, ActivateIndices) == 0x14 && offsetof(CheckActivate, ReturnValue) == 0x28, "CheckActivate layout (LE1)");
// USeqEvent_Touch_execCheckTouchActivate_Parms, the same for CheckUnTouchActivate (Engine_f_structs.h LE1; v0.21.369)
struct CheckTouchActivate { void* InOriginator; void* InInstigator; uint32_t bTest; uint32_t ReturnValue; };
static_assert(offsetof(CheckTouchActivate, bTest) == 0x10 && offsetof(CheckTouchActivate, ReturnValue) == 0x14, "CheckTouchActivate layout (LE1)");
struct ForceActivateInput { int32_t InputIdx; };
struct InterpSetPosition { float NewPosition; uint32_t bJump; };   // v0.21.290: SeqAct_Interp.SetPosition (SDK LE1 0x8)
static_assert(sizeof(InterpSetPosition) == 8, "SDK LE1 USeqAct_Interp_execSetPosition_Parms");
// AActor_execSpawn_Parms (v0.19.1 R1.4 stand-ins; LE3 has no pActorType)
struct ActorSpawn {
    void* SpawnClass; void* SpawnOwner; FNameRaw SpawnTag; FVectorRaw SpawnLocation; FRotatorRaw SpawnRotation;
    void* ActorTemplate; void* pActorType; uint32_t bNoCollisionFail; uint32_t bFindSafeLocation; void* ReturnValue;
};
static_assert(offsetof(ActorSpawn, SpawnLocation) == 0x18 && offsetof(ActorSpawn, ActorTemplate) == 0x30 &&
              offsetof(ActorSpawn, bNoCollisionFail) == 0x40 && offsetof(ActorSpawn, ReturnValue) == 0x48, "Actor.Spawn layout (LE1)");
struct GetMember { int32_t nIndex; void* ReturnValue; };                                  // v0.21.217, BioBaseSquad.GetMember (pack 4, SFXGame_f_structs.h)
static_assert(offsetof(GetMember, ReturnValue) == 4, "LE1 BioBaseSquad.GetMember parms");
struct IntReturn { int32_t ReturnValue; };                                          // BioPlayerSquad.GetPlayerSquadExperience
struct MedigelGet { float ReturnValue; };                                          // UBioPawnBehavior_eventGetMediGel_Parms (v0.19.1 R5)
struct MedigelAdjust { float fAmt; };                                              // UBioPawnBehavior_eventAdjustMediGel_Parms
// ABioWorldInfo_execEndGame_Parms (v0.19.1 R5): optional stringref, then the local PC (frame room for it)
struct EndGame { int32_t srGameOverString; int32_t pad; void* PC; };
static_assert(offsetof(EndGame, PC) == 0x8 && sizeof(EndGame) == 0x10, "BioWorldInfo.EndGame parms (LE1)");
// AActor_execSetBase_Parms / SetPhysics (v0.19.1: undo a local attach of the squadmate a client controls)
struct SetBase { void* NewBase; FVectorRaw NewFloor; void* SkelComp; FNameRaw AttachName; };
struct SetHardAttach { uint32_t bNewHardAttach; };   // Actor.SetHardAttach(optional bool) (dump Engine.txt #151/#152; v0.21.34)
struct SquadEnter { void* oEnterSquad; };            // BioVehicleBehaviorBase.SquadEnter(BioBaseSquad) (dump SFXGame.txt #24510; v0.21.34)
static_assert(offsetof(SetBase, SkelComp) == 0x14 && offsetof(SetBase, AttachName) == 0x1C, "SetBase layout (LE1)");
struct SetPhysics { uint8_t newPhysics; uint8_t pad[3]; };
struct AnimControlGroup { void* InInterpGroup; };   // v0.21.54: UBioPawn_eventFinishAnimControl_Parms
constexpr uint8_t PHYS_Falling = 2;
// APawn_execFlashLocationUpdated_Parms: a shot's effects on a pawn (WeaponFired -> the weapon's PlayFireEffects; zero = stop)
struct FlashLocationUpdated { void* InWeapon; FVectorRaw InFlashLocation; uint32_t bViaReplication; };
static_assert(offsetof(FlashLocationUpdated, InFlashLocation) == 0x08 && offsetof(FlashLocationUpdated, bViaReplication) == 0x14, "FlashLocationUpdated layout (LE1)");
// APlayerController_execClientUpdateLevelStreamingStatus_Parms (a streaming level by package name)
struct UpdateLevelStreaming { FNameRaw PackageName; uint32_t bNewShouldBeLoaded; uint32_t bNewShouldBeVisible; uint32_t bNewShouldBlockOnLoad; };
static_assert(offsetof(UpdateLevelStreaming, bNewShouldBlockOnLoad) == 0x10, "ClientUpdateLevelStreamingStatus layout (LE1)");
// ABioAiController_eventPlayerActivate_Parms: talking to an NPC (fires its BioSeqEvt_OnPlayerActivate events)
struct PlayerActivate { void* Target; uint32_t ReturnValue; };
static_assert(offsetof(PlayerActivate, ReturnValue) == 0x08, "PlayerActivate layout (LE1)");
// ABioPawn_eventDied_Parms (v0.19.0: a lethal report the game's TakeDamage refused)
struct Died { void* Killer; void* DamageType; FVectorRaw HitLocation; uint32_t ReturnValue; };
static_assert(offsetof(Died, HitLocation) == 0x10 && offsetof(Died, ReturnValue) == 0x1C, "Died layout (LE1)");
struct TriggerEventClass { void* InEventClass; void* InInstigator; int32_t ActivateIndex; uint32_t bTest; TArrayRaw ActivatedEvents; uint32_t ReturnValue; };
static_assert(offsetof(TriggerEventClass, ActivatedEvents) == 0x18 && offsetof(TriggerEventClass, ReturnValue) == 0x28, "TriggerEventClass layout (LE1)");
struct ActorTrace { FVectorRaw HitLocation; FVectorRaw HitNormal; FVectorRaw TraceEnd; FVectorRaw TraceStart; uint32_t bTraceActors;
                    FVectorRaw Extent; FTraceHitInfoRaw HitInfo; int32_t ExtraTraceFlags; int32_t ExtraProgrammerFlags; void* ReturnValue; };
static_assert(offsetof(ActorTrace, bTraceActors) == 0x30 && offsetof(ActorTrace, HitInfo) == 0x40 && offsetof(ActorTrace, ReturnValue) == 0x70, "Trace layout (LE1)");
// v0.19.11: UBioSFHandler_BlackScreen_execHide_Parms (script: the frame's locals stParam 0x20 + lstParams 0x10 follow the
// parameter; only the parameter is copied in, the padding is room to spare)
struct BlackScreenHide { uint32_t bWithFade; uint8_t locals[0x30]; };
struct InvokeMethod { FStringRaw sMethodName; };            // UBioSFPanel_execInvokeMethod_Parms (native; v0.20.57)
static_assert(sizeof(InvokeMethod) == 0x10, "InvokeMethod layout (LE1)");
// v0.21.206 (E2469-1): Engine_structs.h FASParams (Type: 0 int, 1 float, 2 string, 3 bool),
// SFXGame_structs.h FCustomMappingDisplayInfo, and the HUD's own helpers (SFXGame_f_structs.h LE1)
struct ASParam { FStringRaw sVar; int32_t nVar; float fVar; uint32_t bVar; uint8_t Type; uint8_t pad[3]; };
static_assert(sizeof(ASParam) == 0x20 && offsetof(ASParam, nVar) == 0x10 && offsetof(ASParam, Type) == 0x1C, "ASParams layout (LE1)");
struct HudMappedPower { FStringRaw sTitle; int32_t nActivatable; int32_t nIconRef; int32_t nBarBehaviorType; int32_t nBarPercentage; int32_t nQtyConsumable; uint8_t eMapSlot; uint8_t pad[3]; };
static_assert(sizeof(HudMappedPower) == 0x28 && offsetof(HudMappedPower, nActivatable) == 0x10 && offsetof(HudMappedPower, eMapSlot) == 0x24, "CustomMappingDisplayInfo layout (LE1)");
struct GetCurrentHealPower { void* oBehavior; void* oPower; int32_t nIndexInPowerArray; uint32_t ReturnValue; };
static_assert(offsetof(GetCurrentHealPower, ReturnValue) == 0x14, "GetCurrentHealPower layout (LE1)");
struct DeriveBarType { void* oPower; uint8_t ReturnValue; uint8_t pad[7]; };
#pragma pack(push, 4)
struct DeriveBarPercentage { uint8_t eBehaviorType; uint8_t pad[3]; void* oPower; int32_t ReturnValue; };
#pragma pack(pop)
static_assert(offsetof(DeriveBarPercentage, oPower) == 0x04 && offsetof(DeriveBarPercentage, ReturnValue) == 0x0C, "DerivePowerBarPercentage layout (LE1)");
static_assert(offsetof(BlackScreenHide, locals) == 0x04, "BlackScreen Hide layout (LE1)");
// v0.19.13 (Track 3 item 4): UBioSFHandler_PartySelection_execFinalizeParty_Parms (+ the local oGV at 0x0C; room to spare),
// UMassEffectGuiManager_execShowPartySelect_Parms (no return value in ME1; + locals), UBioSFManager_execGetPanelByTag_Parms
struct FinalizeParty { uint32_t bAPressed; int32_t nContext; uint32_t bYPressed; uint8_t locals[0x40]; };
static_assert(offsetof(FinalizeParty, nContext) == 0x04 && offsetof(FinalizeParty, bYPressed) == 0x08, "FinalizeParty layout (LE1)");
struct ShowPartySelect { FNameRaw nmForcedHenchman; uint8_t locals[0x40]; };
static_assert(offsetof(ShowPartySelect, locals) == 0x08, "ShowPartySelect layout (LE1)");
struct GetPanelByTag { FNameRaw nmMovieTag; void* ReturnValue; };
static_assert(offsetof(GetPanelByTag, ReturnValue) == 0x08, "GetPanelByTag layout (LE1)");
// v0.19.13 (WORKLIST_0400 Q4): UMassEffectGuiManager_execShowBlackScreen_Parms (+ the local oPanel at 0x04; room to spare)
struct GuiShowBlackScreen { uint32_t bWithFade; uint8_t locals[0x30]; };
static_assert(offsetof(GuiShowBlackScreen, locals) == 0x04, "MassEffectGuiManager.ShowBlackScreen layout (LE1)");
// v0.20.0 (Track 3 item 10): UBioTalentContainer_exec{GetTalentRank,GetTalentLevelUpIndex,GetTalentLevelUpRank}_Parms (an int
// in, an int out), {CanIncrement,Increment}LevelUpRank (an index in); Initialize/Apply/ClearLevelUp take BoolReturn.
// ABioSPGame_execGetSimpleString_Parms (static native: a strref's text; the engine string is not freed, callers cache).
struct TalentIntOut { int32_t In; int32_t Out; uint32_t ReturnValue; };
static_assert(offsetof(TalentIntOut, Out) == 0x04 && offsetof(TalentIntOut, ReturnValue) == 0x08, "BioTalentContainer int/out layout (LE1)");
struct TalentIndex { int32_t talentIndex; uint32_t ReturnValue; };
static_assert(offsetof(TalentIndex, ReturnValue) == 0x04, "BioTalentContainer.IncrementLevelUpRank layout (LE1)");
struct StaticTalentData { void* Data; int32_t Count; int32_t Max; uint32_t ReturnValue; };   // ..._execGetStaticLevelUpTalentData_Parms (the array is the engine's; not freed)
static_assert(offsetof(StaticTalentData, ReturnValue) == 0x10, "BioTalentContainer.GetStaticLevelUpTalentData layout (LE1)");
struct TalentScale { int32_t Id; int32_t rankIncrement; };                          // ..._execScaleTalentByIncrement_Parms (no return)
static_assert(sizeof(TalentScale) == 0x08, "BioTalentContainer.ScaleTalentByIncrement layout (LE1)");
struct TalentDebugData { void* Data; int32_t Count; int32_t Max; int32_t SimpleStart; uint32_t ReturnValue; };   // ..._execGetTalentDebugData_Parms (engine's array; not freed)
static_assert(offsetof(TalentDebugData, SimpleStart) == 0x10 && offsetof(TalentDebugData, ReturnValue) == 0x14, "BioTalentContainer.GetTalentDebugData layout (LE1)");
struct GetSimpleString { int32_t StrRef; uint32_t bParse; FStringRaw ReturnValue; };
static_assert(offsetof(GetSimpleString, ReturnValue) == 0x08, "BioSPGame.GetSimpleString layout (LE1)");
// v0.20.1: UBioInventory_exec{SubsumeResources,SubsumeItems,TickerItems}_Parms; BioActorBehavior.GetInventory takes ObjectReturn
struct SubsumeResources { void* Other; void* notifier; uint32_t bUseTalentAdjustedResources; uint32_t bFlagAsNew; uint32_t ReturnValue; };
static_assert(offsetof(SubsumeResources, bUseTalentAdjustedResources) == 0x10 && offsetof(SubsumeResources, ReturnValue) == 0x18, "BioInventory.SubsumeResources layout (LE1)");
struct SubsumeItems { void* Other; uint32_t bFlagAsNew; uint32_t ReturnValue; };
static_assert(offsetof(SubsumeItems, bFlagAsNew) == 0x08 && offsetof(SubsumeItems, ReturnValue) == 0x0C, "BioInventory.SubsumeItems layout (LE1)");
struct TickerItems { void* notifier; };
// v0.20.23: UBioPawnBehavior_execPlayDamageAnim_Parms (TakeDamage above is BioPawn's hit event, read by PortReact)
struct PlayDamageAnim { float fDamage; FVectorRaw vMomentum; };
static_assert(offsetof(PlayDamageAnim, vMomentum) == 0x04 && sizeof(PlayDamageAnim) == 0x10, "BioPawnBehavior.PlayDamageAnim layout (LE1)");
// v0.20.26: ABioPawn_execIsCombatActionState_Parms (CanFireWeapon / IsFiring use BoolReturn above)
struct IsCombatActionState { uint8_t EActionState; uint8_t pad[3]; uint32_t ReturnValue; };
static_assert(offsetof(IsCombatActionState, ReturnValue) == 0x04, "BioPawn.IsCombatActionState layout (LE1)");
// v0.20.134: UBioPawnBehavior_execSetActionState_Parms (SFXGame_f_structs.h LE1); 0 = weapon away (the game's holster, SFXGame.txt
// script around PlayerSquadSetActionState), 1 = drawn (BioPawn.DrawPrimaryWeapon)
struct SetActionState { uint8_t eState; uint8_t pad[3]; float fDelay; uint8_t ReturnValue; uint8_t pad2[3]; };
static_assert(offsetof(SetActionState, fDelay) == 0x04 && offsetof(SetActionState, ReturnValue) == 0x08, "BioPawnBehavior.SetActionState layout (LE1)");
// v0.20.49: UBioPawnItemInterface_exec{Equip,SetQuickSlot}, UBioItemXModdable_exec{InstallXMod,UninstallXMod}, UBioInventory_exec{Add,Remove},
// UBioEquipment_execReattachAllWeapons, UBioItem_execGenerateName (out FString, the engine's)
struct ItemEquip { int32_t nItemIndex; int32_t ReturnValue; };
struct ItemQuickSlot { uint8_t Type; uint8_t pad[3]; int32_t nInvItem; int32_t ReturnValue; };
static_assert(offsetof(ItemQuickSlot, nInvItem) == 0x04 && offsetof(ItemQuickSlot, ReturnValue) == 0x08, "BioPawnItemInterface.SetQuickSlot layout (LE1)");
struct InstallXMod { void* xMod; int32_t Index; int32_t ReturnValue; };
static_assert(offsetof(InstallXMod, Index) == 0x08 && offsetof(InstallXMod, ReturnValue) == 0x0C, "BioItemXModdable.InstallXMod layout (LE1)");
struct UninstallXMod { int32_t Type; int32_t Index; void* ReturnValue; };
static_assert(offsetof(UninstallXMod, ReturnValue) == 0x08, "BioItemXModdable.UninstallXMod layout (LE1)");
struct InventoryAdd { void* Item; int32_t ReturnValue; };
static_assert(offsetof(InventoryAdd, ReturnValue) == 0x08, "BioInventory.Add layout (LE1)");
struct InventoryRemove { int32_t nIndex; void* ReturnValue; };   // pack(4): the return at 0x04 as the SDK
static_assert(offsetof(InventoryRemove, ReturnValue) == 0x04, "BioInventory.Remove layout (LE1)");
struct ReattachWeapons { void* Pawn; uint32_t ReturnValue; };
static_assert(offsetof(ReattachWeapons, ReturnValue) == 0x08, "BioEquipment.ReattachAllWeapons layout (LE1)");
struct GenerateName { FStringRaw sName; };
struct ChangeQuickSlot { uint8_t eSlot; };   // UBioPawnItemInterface_execChangeToQuickSlot_Parms (v0.20.51)
// v0.21.139 (J5, the squad menu's item pictures): the numbers ME1's inventory movie shows an item by (gotoAndStop(n)):
// UBioItem_execComputeCategoryDisplayInfo_Parms (native; out stringref, stringref, int categoryGuiIcon), FBioManufacturerDetails
// via UBioItemSophisticated_execGetManufacturerInfo_Parms (native), UBioItem_execGetItemPropertyInfo_Parms (script; locals nRowID, N)
struct CategoryDisplayInfo { int32_t categoryNameRef; int32_t categoryDescRef; int32_t categoryGuiIcon; uint32_t ReturnValue; };
static_assert(offsetof(CategoryDisplayInfo, categoryGuiIcon) == 0x08 && offsetof(CategoryDisplayInfo, ReturnValue) == 0x0C, "BioItem.ComputeCategoryDisplayInfo layout (LE1)");
struct ManufacturerInfo { int32_t srName; int32_t srDescription; int32_t nIcon; };
static_assert(offsetof(ManufacturerInfo, nIcon) == 0x08 && sizeof(ManufacturerInfo) == 0x0C, "BioItemSophisticated.GetManufacturerInfo layout (LE1)");
struct ItemPropertyInfo { int32_t nItemPropertyIndex; int32_t srName; int32_t srDescription; int32_t nIconIndex; uint32_t ReturnValue; int32_t locals[4]; };
static_assert(offsetof(ItemPropertyInfo, nIconIndex) == 0x0C && offsetof(ItemPropertyInfo, ReturnValue) == 0x10, "BioItem.GetItemPropertyInfo layout (LE1)");
// v0.20.57 (stores): script functions get room for their locals, as BlackScreenHide does
struct ShopHandleEvent { uint8_t nCommand; uint8_t pad[3]; TArrayRaw Parameters; uint8_t locals[0x48]; };   // UBioSFHandler_Shop_execHandleEvent_Parms
static_assert(offsetof(ShopHandleEvent, Parameters) == 0x04, "BioSFHandler_Shop.HandleEvent layout (LE1)");
struct ShopPrice { float basePrice; int32_t ReturnValue; uint8_t locals[0x18]; };   // CalculatePurchase/SellPriceFromBasePrice
struct ShopRebuild { int32_t nSetGUIIndex; uint32_t needsFullRefresh; int32_t I; uint8_t pad[4]; };   // v0.21.2: UBioSFHandler_Shop_execRebuildAndUpdateShopInventory_Parms (+ its local)
struct ShopItemPrice { int32_t masterIndex; float ReturnValue; };                    // ABioShop_execGetItemPriceAtMasterIndex_Parms
struct LoadGameItem { int32_t nID; uint8_t sophistication; uint8_t pad[3]; FNameRaw nmPackage; void* InOuter; int32_t manuID;
                      void* InExistingObject; void* ReturnValue; };                 // UBioItemImporter_execLoadGameItem_Parms (static native)
static_assert(offsetof(LoadGameItem, nmPackage) == 0x08 && offsetof(LoadGameItem, InOuter) == 0x10 && offsetof(LoadGameItem, manuID) == 0x18 &&
              offsetof(LoadGameItem, InExistingObject) == 0x1C && offsetof(LoadGameItem, ReturnValue) == 0x24, "BioItemImporter.LoadGameItem layout (LE1)");
struct StateTransition { int32_t nTransition; int32_t nParam; };                    // ABioWorldInfo_execExecuteStateTransition_Parms
struct InventoryFull { int32_t o_nOverBy; int32_t i_nItemsToAdd; uint32_t ReturnValue; };   // ABioPlayerSquad_execIsInventoryFull_Parms
struct ShowShopGui { void* shop; uint32_t ReturnValue; uint8_t locals[0x18]; };      // UMassEffectGuiManager_eventShowShopGui_Parms (probe)
static_assert(offsetof(ShowShopGui, ReturnValue) == 0x08, "MassEffectGuiManager.ShowShopGui layout (LE1)");
// v0.20.94 (ME1 QA's 001025: a command-menu pick casts at once, locally only): BioSFHandler_HUD.HandleEvent(byte nCommand,
// const out array<string> lstArguments) (UBioSFHandler_HUD_execHandleEvent_Parms, LExSDK LE1 SFXGame_f_structs.h)
struct HudHandleEvent { uint8_t nCommand; uint8_t pad[3]; TArrayRaw lstArguments; };
static_assert(offsetof(HudHandleEvent, lstArguments) == 0x04, "BioSFHandler_HUD.HandleEvent layout (LE1)");
// v0.21.268 (me1-qa coverage probes): BioPawnBehavior.GiveXP(int nAmt) / GetXP() (UBioPawnBehavior_execGiveXP_Parms / execGetXP_Parms),
// MassEffectGuiManager.ShowSubMenuGui(Name) -> BioSFPanel and HideGuiByTag(Name) (eventShowSubMenuGui_Parms / eventHideGuiByTag_Parms;
// LExSDK LE1 SFXGame_f_structs.h, pack 4; E:\ME LE 1 Dump\SFXGame.txt #21597)
struct GiveXP { int32_t nAmt; };
struct ShowSubMenuGui { FNameRaw GuiName; void* ReturnValue; };
static_assert(offsetof(ShowSubMenuGui, ReturnValue) == 0x08, "MassEffectGuiManager.ShowSubMenuGui layout (LE1)");
struct HideGuiByTag { FNameRaw sTag; };
// v0.20.105 (D2): UBioVehicleBehaviorBase_execSetDesiredTurretAimPoint_Parms (native; LExSDK LE1 SFXGame_f_structs.h)
struct TurretAimPoint { int32_t nTurretIndex; FVectorRaw vTargetLocation; FRotatorRaw ReturnValue; };
static_assert(offsetof(TurretAimPoint, vTargetLocation) == 0x04 && offsetof(TurretAimPoint, ReturnValue) == 0x10 && sizeof(TurretAimPoint) == 0x1C,
              "BioVehicleBehaviorBase.SetDesiredTurretAimPoint layout (LE1)");
// v0.21.94 (G9): UBioActorBehavior_execAcquireActive_Parms / _execReleaseActiveByClass_Parms (native; LExSDK LE1 SFXGame_f_structs.h)
struct AcquireActive { void* clsActive; uint32_t bAutoStartActive; void* ReturnValue; };
static_assert(offsetof(AcquireActive, bAutoStartActive) == 0x08 && offsetof(AcquireActive, ReturnValue) == 0x0C && sizeof(AcquireActive) == 0x14,
              "BioActorBehavior.AcquireActive layout (LE1)");
struct SetCurrentPower { FNameRaw nmPower; float fCooldownRemaining; uint32_t ReturnValue; };   // UBioEpicPawnBehavior_execSetCurrentPower_Parms (SFXGame_f_structs.h LE1)
static_assert(offsetof(SetCurrentPower, fCooldownRemaining) == 0x08 && offsetof(SetCurrentPower, ReturnValue) == 0x0C, "BioEpicPawnBehavior.SetCurrentPower layout (LE1)");
struct AtEdgeSlot { float Tolerance; uint32_t bMustLean; uint32_t ReturnValue; };    // v0.21.114: ABioPawn_execIsAtLeftEdgeSlot_Parms (and Right)
static_assert(offsetof(AtEdgeSlot, ReturnValue) == 0x08, "BioPawn.IsAtLeftEdgeSlot layout (LE1)");
struct PlayAnim { uint32_t bLoop; float InRate; float StartTime; };                 // v0.21.109: UAnimNodeSequence_execPlayAnim_Parms (Engine_f_structs.h LE1)
static_assert(sizeof(PlayAnim) == 0x0C, "AnimNodeSequence.PlayAnim layout (LE1)");
struct SetOwner { void* NewOwner; };                                               // v0.21.104: AActor_execSetOwner_Parms (native 272; Engine_f_structs.h)
static_assert(sizeof(SetOwner) == 0x08, "Actor.SetOwner layout (LE1)");
struct SearchForActive { void* clsActive; void* ReturnValue; };                     // v0.21.95: UBioActorBehavior_execSearchForActive_Parms
static_assert(offsetof(SearchForActive, ReturnValue) == 0x08, "BioActorBehavior.SearchForActive layout (LE1)");
struct ReleaseActiveByClass { void* oActiveToRelease; uint32_t ReturnValue; };
static_assert(offsetof(ReleaseActiveByClass, ReturnValue) == 0x08, "BioActorBehavior.ReleaseActiveByClass layout (LE1)");
struct EnterVehicle { void* oVehicle; uint32_t ReturnValue; };                       // ABioPlayerController_execBioEnterVehicle_Parms (native)
static_assert(offsetof(EnterVehicle, ReturnValue) == 0x08, "BioPlayerController.BioEnterVehicle layout (LE1)");
// v0.21.284 (probe mako use): UBioActorBehavior_execIsWithinUseRange_Parms (SFXGame_f_structs.h; native)
struct IsWithinUseRange { float X, Y, Z; uint32_t ReturnValue; };
static_assert(offsetof(IsWithinUseRange, ReturnValue) == 0x0C, "BioActorBehavior.IsWithinUseRange layout (LE1)");
// v0.20.112 (D2-9, ME1 QA 001091: SetLocation alone is undone by the vehicle's rigid body): ABioVehicleBase_execOnTeleport_Parms
// (LExSDK LE1 SFXGame_f_structs.h; script, E:\ME LE 1 Dump\SFXGame.txt #24702: with Action None it puts the rigid body at Location,
// sets its rotation and kills its momentum). The local oPlayerController follows the parameter.
struct VehicleOnTeleport { void* Action; void* oPlayerController; };
static_assert(offsetof(VehicleOnTeleport, oPlayerController) == 0x08 && sizeof(VehicleOnTeleport) == 0x10, "BioVehicleBase.OnTeleport layout (LE1)");
// v0.20.115 (galaxy-map line): UBio2DA_execGetIntEntryNumN_Parms / GetStringEntryNumN / GetNameEntryNumN (LExSDK LE1 Engine_f_structs.h)
struct Bio2DAIntNumN { int32_t nRowID; FNameRaw sColumn; int32_t nEntry; uint32_t ReturnValue; };
static_assert(offsetof(Bio2DAIntNumN, sColumn) == 0x04 && offsetof(Bio2DAIntNumN, nEntry) == 0x0C && offsetof(Bio2DAIntNumN, ReturnValue) == 0x10,
              "Bio2DA.GetIntEntryNumN layout (LE1)");
struct TravelConfirm { uint32_t bAPressed; int32_t nContext; };   // v0.20.120: UBioSFHandler_GalaxyMap_execTravelConfirm_Parms (LExSDK LE1 SFXGame_f_structs.h)
static_assert(offsetof(TravelConfirm, nContext) == 0x04 && sizeof(TravelConfirm) == 0x08, "BioSFHandler_GalaxyMap.TravelConfirm layout (LE1)");
struct Bio2DAFloatNumN { int32_t nRowID; FNameRaw sColumn; float fEntry; uint32_t ReturnValue; };   // v0.20.117 (probe galaxy row)
static_assert(offsetof(Bio2DAFloatNumN, fEntry) == 0x0C && offsetof(Bio2DAFloatNumN, ReturnValue) == 0x10, "Bio2DA.GetFloatEntryNumN layout (LE1)");
struct Bio2DAColumnName { int32_t nColumn; FNameRaw ReturnValue; };   // UBio2DA_execGetColumnName_Parms
static_assert(offsetof(Bio2DAColumnName, ReturnValue) == 0x04, "Bio2DA.GetColumnName layout (LE1)");
struct Bio2DAStringNumN { int32_t nRowID; FNameRaw sColumn; FStringRaw sEntry; uint32_t ReturnValue; };
static_assert(offsetof(Bio2DAStringNumN, sEntry) == 0x0C && offsetof(Bio2DAStringNumN, ReturnValue) == 0x1C, "Bio2DA.GetStringEntryNumN layout (LE1)");
struct Bio2DANameNumN { int32_t nRowID; FNameRaw sColumn; FNameRaw nEntry; uint32_t ReturnValue; };
static_assert(offsetof(Bio2DANameNumN, nEntry) == 0x0C && offsetof(Bio2DANameNumN, ReturnValue) == 0x14, "Bio2DA.GetNameEntryNumN layout (LE1)");
// v0.20.135 (cover on copies, research): Engine FCoverRecord (Engine_structs.h LE1, 0x14), ABioBaseSquad_execFindCoverNearPoint_Parms,
// ABioAiController_execPushUseCover_Parms (SFXGame_f_structs.h LE1). The game's AI takes a cover slot through PushUseCover.
struct CoverRecord { void* oCoverObject; int32_t nCoverSlot; int32_t nRank; float fDist; };
static_assert(sizeof(CoverRecord) == 0x14 && offsetof(CoverRecord, nCoverSlot) == 0x08, "Engine.CoverLink.CoverRecord (LE1)");
struct FindCoverNearPoint { FVectorRaw vPoint; TArrayRaw aoCoverFrom; TArrayRaw aoCoverFromRanks; float fMaxRange; void* oWhoSeeksCover;
                            void* NoCoverAgainst; int32_t nMinRank; CoverRecord ReturnValue; };
static_assert(offsetof(FindCoverNearPoint, aoCoverFrom) == 0x0C && offsetof(FindCoverNearPoint, fMaxRange) == 0x2C &&
              offsetof(FindCoverNearPoint, oWhoSeeksCover) == 0x30 && offsetof(FindCoverNearPoint, nMinRank) == 0x40 &&
              offsetof(FindCoverNearPoint, ReturnValue) == 0x44, "BioBaseSquad.FindCoverNearPoint layout (LE1)");
// v0.20.135: UBioSFHandler_Conversation_execSelectConversationEntry_Parms (a wheel click: BioConvWheelPositions 0 middle right,
// 1 bottom right, 2 bottom left, 3 middle left, 4 top left, 5 top right)
struct SelectConversationEntry { uint8_t nWheelLocation; uint8_t pad[3]; uint32_t ReturnValue; };
static_assert(offsetof(SelectConversationEntry, ReturnValue) == 0x04, "BioSFHandler_Conversation.SelectConversationEntry layout (LE1)");
struct CoverSlotLocation { int32_t SlotIdx; uint32_t bForceUseOffset; FVectorRaw ReturnValue; };   // v0.20.137: ACoverLink_execGetSlotLocation_Parms
static_assert(offsetof(CoverSlotLocation, ReturnValue) == 0x08, "CoverLink.GetSlotLocation layout (LE1)");
struct CoverSlotRotation { int32_t SlotIdx; uint32_t bForceUseOffset; FRotatorRaw ReturnValue; };   // v0.20.139: ACoverLink_execGetSlotRotation_Parms
static_assert(offsetof(CoverSlotRotation, ReturnValue) == 0x08, "CoverLink.GetSlotRotation layout (LE1)");
struct BehaviorSetActive { uint32_t bSetActive; };   // v0.21.7: UBioActorBehavior_execSetActive_Parms (SFXGame_f_structs.h LE1 #8500)
struct SetActiveChild { int32_t ChildIndex; float BlendTime; };   // v0.20.139: UAnimNodeBlendList_execSetActiveChild_Parms (Engine_f_structs.h LE1)
struct CanDoCoverAction { uint8_t CovAction; uint8_t pad[3]; uint32_t bPrecise; uint32_t bTestCamera; uint32_t ReturnValue; };   // v0.20.140: ABioPawn_execCanDoCoverAction_Parms
static_assert(offsetof(CanDoCoverAction, bPrecise) == 0x04 && offsetof(CanDoCoverAction, ReturnValue) == 0x0C, "BioPawn.CanDoCoverAction layout (LE1)");
struct PushUseCover { CoverRecord oCoverInfo; void* ReturnValue; };
static_assert(offsetof(PushUseCover, ReturnValue) == 0x14, "BioAiController.PushUseCover layout (LE1)");
// v0.21.12 (D1/D8): ABioWeaponRanged_exec*_Parms (SFXGame_f_structs.h LE1)
struct BulletTraceEffect { FVectorRaw vHitPoint; };                      // DoBulletTraceEffect(const out Vector)
static_assert(sizeof(BulletTraceEffect) == 0x0C, "BioWeaponRanged.DoBulletTraceEffect layout (LE1)");
struct MuzzleFlashState { uint32_t bState; };                            // SetMuzzleFlashState(bool)
struct WeaponRanges { float MinRange, BestRange, MaxRange; };              // v0.21.334: BioWeaponRanged.WeaponRanges(out, out, out)
struct MuzzleLoc { FVectorRaw ReturnValue; };                            // GetMuzzleLoc()
struct WeaponVisualEffect { uint8_t Effect; uint8_t pad[3]; uint32_t bCacheEffect; void* ReturnValue; };   // GetVisualEffect(EBioWeaponVisualEffect, bool)
static_assert(offsetof(WeaponVisualEffect, bCacheEffect) == 0x04 && offsetof(WeaponVisualEffect, ReturnValue) == 0x08, "BioWeaponRanged.GetVisualEffect layout (LE1)");
struct CueDuration { float ReturnValue; };   // v0.21.383: SoundCue.GetCueDuration
struct ActorPlaySound { void* InSoundCue; uint32_t bNotReplicated, bNoRepToOwner, bStopWhenOwnerDestroyed; float SoundLocation[3]; uint32_t bNoRepToRelevant; };   // v0.21.383: Actor.PlaySound
static_assert(offsetof(ActorPlaySound, SoundLocation) == 0x14 && offsetof(ActorPlaySound, bNoRepToRelevant) == 0x20, "Actor.PlaySound layout (LE1)");
struct ReleaseWeaponVisualEffect { uint8_t Effect; };                    // ReleaseVisualEffect(EBioWeaponVisualEffect)
struct VisualEffectSetState { uint8_t eState; uint8_t pad[3]; uint32_t bForceSetState; uint32_t bPlayAudio; uint32_t bForceKill; uint32_t ReturnValue; };   // ABioVisualEffect_execSetState_Parms (v0.21.70)
static_assert(offsetof(VisualEffectSetState, ReturnValue) == 0x10, "BioVisualEffect.SetState layout (LE1)");
struct VisualEffectSetPaused { uint32_t bPause; uint32_t bForceRefresh; uint32_t ReturnValue; };   // ABioVisualEffect_execSetPaused_Parms
} // namespace Parms

#pragma pack(pop)

} // namespace Sdk
} // namespace ME3Coop
