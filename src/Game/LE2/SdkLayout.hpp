#pragma once
// Mass Effect 2 LE: every engine offset, bitmask and UFunction parameter layout the mod uses, in one place
// (v0.16.0, ME1/ME2 port step 2: the subset the shared code needs; the game layer adds its own as it grows).
//
// Source of truth: extern/LExSDK/LE2 (TheFeckless generator, MELE fork) for MassEffect2.exe 2.0.0.48602.
// NEVER copy a value from LE3's SdkLayout.hpp: offsets, masks and parameter structs differ between the games
// (docs/PORT_LE1_LE2.md). Every value below was read from the LE2 headers on 2026-10-17. Confirmed in game by Stage 1
// run 1 (2026-10-17, TESTING.md): the RVAs, vtable[72], iNative 0xD4, Actor/Pawn/Controller/WorldInfo reads,
// m_playerSquad + Members (stride 0x3C), EnableAI, health/shields, CurrentSaveGame/Filename, QueueSaveGameCommand,
// bPlayersOnly 0x7D8 & 0x80, game modes 0 and 7, m_oCurrentConversation. Runs 2-3: all 13 game modes (by class),
// GameModeBase.Bindings stride 0x1C, m_bPausedByFocusLoss 0xB0C & 0x400, PowerManager.Powers/PowerName/Rank,
// SquadOrderUsePower (self-cast fired), m_oGlobalVariables + BoolVariables. The rest is still SDK-only.
//
// Parameter structs follow the SDK's #pragma pack(4), like LE3's, with static_asserts on the offsets used.

#include <cstddef>
#include <cstdint>

namespace ME3Coop {
namespace Sdk {

// --- Global RVAs (extern/LExSDK/LE2/SdkInitializer.h: LEx_OBJOBJECTS, LEx_NAME_POOLS) -------------------------
constexpr uintptr_t RVA_GNames   = 0x1668A10;
constexpr uintptr_t RVA_GObjects = 0x173CC48;
constexpr uintptr_t RVA_FNameFromText = 0x72BD0;   // FName::FName(const wchar_t*, EFindName: 1 = add); v0.21.334, read in the image (the landing +0x9FA3E0 calls it at +0x9FAB2E)
constexpr int VTable_ProcessEvent = 72;            // Core_classes.h UObject::ProcessEvent (0x240) / 8

// --- Core.Object / Field / Function (Core_classes.h) ---------------------------------------------------------
constexpr size_t Object_Index           = 0x0008;  // int ObjectInternalInteger: this object's slot in GObjects (v0.18.0, SDK LE2 Core_classes.h)
constexpr size_t Object_ObjectFlags     = 0x000C;  // FQWord
static_assert(Object_Index + 4 == Object_ObjectFlags, "ObjectInternalInteger sits right before ObjectFlags");
constexpr size_t Object_Outer           = 0x0040;
constexpr size_t Object_Name            = 0x0048;
constexpr size_t Object_Class           = 0x0050;
constexpr size_t Object_ObjectArchetype = 0x0058;
constexpr size_t Field_SuperField       = 0x0060;  // UField.SuperField (NOT AUTO-GENERATED)
constexpr size_t Field_Next             = 0x0068;  // v0.21.102: UField* UField.Next (SDK LE2 Core_classes.h; property lookup by name)
constexpr size_t Struct_Children        = 0x0070;  // v0.21.102: UField* UStruct.Children (SDK LE2 Core_classes.h)
static_assert(Field_Next == Field_SuperField + 8 && Struct_Children == Field_Next + 8, "UField/UStruct (LE2)");
constexpr size_t Function_FunctionFlags = 0x00D0;  // UFunction (NOT AUTO-GENERATED; LE3 0xE0)
constexpr size_t Function_iNative       = 0x00D4;  // short (LE3 0xE4)
constexpr uint64_t RF_PendingKill       = 0x0000000020000000ull;  // UE3 UnObjBas.h (same engine)

// --- Engine.Actor / Pawn / Controller / PlayerController / Camera / WorldInfo (Engine_classes.h) --------------
constexpr size_t Actor_Location     = 0x0118;      // AActor (LE3 0x108)
constexpr size_t Actor_Rotation     = 0x0124;
constexpr size_t Actor_PrePivot     = 0x013C;   // FVector (v0.21.222): LocalToWorld takes it off the location
constexpr size_t Actor_Velocity     = 0x0148;
constexpr size_t Actor_WorldInfo    = 0x01B0;
constexpr size_t Actor_Tag          = 0x01B8;      // FName
constexpr size_t Actor_UniqueTag    = 0x01C0;      // FName (LE2 SDK Engine_classes.h, AActor)
constexpr size_t SeqActPossess_Flags = 0x0100;     // USeqAct_Possess: bKillOldPawn 0x1, bTryToLeaveVehicle 0x2
constexpr uint32_t SeqActPossess_bKillOldPawn = 0x1;
constexpr size_t Pawn_Controller    = 0x03D8;      // APawn
// v0.19.96 (REVIEW O2, the probe animwatch): the pawn's mesh and the anim tree (LE2 SDK Engine_classes.h / Engine_structs.h)
constexpr size_t Pawn_Mesh                  = 0x0458;   // USkeletalMeshComponent* (APawn)
constexpr size_t SkelMeshComp_Animations    = 0x0274;   // UAnimNode* the tree's root (USkeletalMeshComponent)
// v0.19.106 (the user's 6 Nov decision: an outfit change shown at once; ME3 v0.18.75/76's outfitlive): the pawn's mesh parts
constexpr size_t SkelMeshComp_SkeletalMesh  = 0x025C;   // USkeletalMesh* (USkeletalMeshComponent)
constexpr size_t MeshComp_Materials         = 0x0228;   // TArray<UMaterialInterface*> (UMeshComponent)
constexpr size_t BioPawn_HeadMesh           = 0x085C;   // USkeletalMeshComponent* (ABioPawn)
constexpr size_t BioPawn_HairMesh           = 0x086C;
constexpr size_t BioPawn_HeadGearMesh       = 0x0874;
constexpr size_t BioPawn_VisorMesh          = 0x087C;
constexpr size_t BioPawn_FacePlateMesh      = 0x0884;
constexpr size_t Henchman_HelmetMesh        = 0x0B74;   // USkeletalMeshComponent* (ASFXPawn_Henchman)
static_assert(SkelMeshComp_Animations == SkelMeshComp_SkeletalMesh + 0x18 && BioPawn_FacePlateMesh == BioPawn_HairMesh + 0x18, "LE2 mesh parts");
// v0.21.219 (me2-qa 003930: Shepard missing in our shuttle scene), animwatch's drawing part (LE2 SDK Engine_classes.h, SFXGame_classes.h)
constexpr size_t ActorComp_Flags            = 0x0080;   // bAttached 0x1, bNeedsReattach 0x4, bNeedsUpdateTransform 0x8 (UActorComponent; v0.21.314)
static_assert(ActorComp_Flags + 0x0C == 0x008C, "LE2 UActorComponent: PrimitiveComponent's Bounds follow at 0x8C");
constexpr size_t PrimComp_Bounds            = 0x008C;   // FBoxSphereBounds: Origin first (UPrimitiveComponent)
constexpr size_t PrimComp_Flags             = 0x0168;   // HiddenGame 0x4, bOwnerNoSee 0x10, bOnlyOwnerSee 0x20
constexpr size_t PrimComp_Translation       = 0x01E0;   // FVector (v0.21.221)
constexpr size_t PrimComp_LastRenderTime    = 0x020C;   // float, WorldInfo.TimeSeconds
constexpr size_t SkelMeshComp_AnimSets      = 0x0324;   // TArray<UAnimSet*>
constexpr size_t SkelMeshComp_Flags440      = 0x0440;   // bUpdateSkelWhenNotRendered 0x4
constexpr size_t PawnBehavior_Flags33C      = 0x033C;   // m_bInMatinee 0x4 (UBioPawnBehavior)
static_assert(SkelMeshComp_Flags440 > SkelMeshComp_AnimSets && PrimComp_LastRenderTime == 0x020C, "LE2 animwatch");
constexpr size_t AnimObject_SkelComponent   = 0x0060;   // USkeletalMeshComponent* (UAnimObject, before UAnimNode at 0x68; Engine_classes.h LE2)
constexpr size_t AnimNode_NodeName          = 0x00C0;   // FName (UAnimNode)
static_assert(AnimObject_SkelComponent == 0x0060 && AnimObject_SkelComponent + 8 == 0x0068 && AnimNode_NodeName > AnimObject_SkelComponent, "UAnimObject.SkelComponent (LE2)");
constexpr size_t AnimNode_TotalWeight       = 0x00D0;   // float NodeTotalWeight
constexpr size_t AnimBlend_Children         = 0x00E8;   // TArray<FAnimBlendChild> (UAnimNodeBlendBase)
constexpr size_t AnimBlendChild_Size        = 0x0040;   // FAnimBlendChild: RootMotion 0x00, Name 0x20, Anim 0x28, Weight 0x30
constexpr size_t AnimBlendChild_Name        = 0x0020;
constexpr size_t AnimBlendChild_Anim        = 0x0028;
constexpr size_t AnimBlendChild_Weight      = 0x0030;
constexpr size_t AnimBlendList_ActiveChild  = 0x0114;   // int ActiveChildIndex (UAnimNodeBlendList)
constexpr size_t AnimSeq_Name               = 0x00E8;   // FName AnimSeqName (UAnimNodeSequence)
constexpr size_t AnimSeq_AnimSeq            = 0x00F0;   // UAnimSequence* the one found by that name (UAnimNodeSequence)
constexpr size_t AnimSeq_Rate               = 0x0110;   // float
constexpr size_t AnimSeq_CurrentTime        = 0x0114;   // float
constexpr size_t AnimSeq_Flags              = 0x0130;   // bPlaying 0x1
// v0.19.97 (P96-1, 000838: a played hub squadmate's BioAnimNodeBlendByAction stays on child 10 Gestures while it walks): the
// station Kismet's BioSeqAct_SetGestureMode (GestureMode_Off = 1) and its Pawns variable's tag (LE2 SDK SFXGame_classes.h)
constexpr int    BlendByAction_Gestures     = 10;       // EBioActionAnimNode ACTION_ANIM_NODE_GESTURES (SFXGame.txt #1756)
constexpr size_t SetGestureMode_GestureMode = 0x011C;   // byte (UBioSeqAct_SetGestureMode): 0 On, 1 Off
constexpr size_t SeqVarFindByTag_Tag        = 0x00B4;   // FString m_sObjectTagToFind (UBioSeqVar_ObjectFindByTag)
static_assert(AnimBlendChild_Anim == AnimBlendChild_Name + 8 && AnimBlendChild_Weight == AnimBlendChild_Anim + 8 &&
              AnimSeq_CurrentTime == AnimSeq_Rate + 4 && AnimNode_TotalWeight == AnimNode_NodeName + 0x10, "LE2 anim nodes");
constexpr size_t Pawn_NextPawn      = 0x03E0;
constexpr size_t Pawn_InvManager    = 0x0478;
// v0.21.58 (me2-qa 002104: a death on a client's screen left its pawn with no inventory): APawn.InventoryManagerClass (UClass*,
// Engine_classes.h LE2 0x0304); Pawn.PostBeginPlay spawns it (Engine.txt #17950s), InventoryManager.OwnerDied destroys it and sets
// Pawn.InvManager = None (#16402), and BioPawn.Resurrect never spawns another
constexpr size_t Pawn_InventoryManagerClass = 0x0304;
static_assert(Pawn_InventoryManagerClass < Pawn_InvManager, "SDK LE2 APawn.InventoryManagerClass");
constexpr size_t Pawn_Weapon        = 0x0480;
// v0.19.114 (the user's 6 Nov decision: a second player as the Hammerhead's gunner; research): AVehicle.Driver (Engine_classes.h LE2)
constexpr size_t Vehicle_Driver     = 0x0620;
constexpr size_t Pawn_DrivenVehicle = 0x0468;      // v0.19.173: APawn.DrivenVehicle (AVehicle*, Engine_classes.h LE2)
// v0.19.174: APawn.Health / HealthMax (int, Engine_classes.h LE2). Pawn.Died sets Health <= 0; BioPawn.Resurrect restores only the
// damage module; Pawn.StartDriving and Vehicle.DriverEnter refuse a driver with Health <= 0 (Engine.txt #18125, #26138)
constexpr size_t Pawn_Health        = 0x0570;
constexpr size_t Pawn_HealthMax     = 0x0574;
constexpr size_t Controller_Enemy      = 0x046C;          // v0.21.105: APawn* AController.Enemy (Engine_classes.h LE2)
constexpr size_t BioAi_FireTarget      = 0x0554;          // v0.21.105: AActor* ABioAiController.FireTarget (SFXGame_classes.h LE2)
constexpr size_t BioAi_ForcedTarget    = 0x055C;          // AActor* (SFXAI_Core.SelectTarget takes it outright when valid)
constexpr size_t BioAi_PreferredTarget = 0x0564;          // AActor* (SelectTarget rates it x1.9)
static_assert(BioAi_FireTarget + 8 == BioAi_ForcedTarget && BioAi_ForcedTarget + 8 == BioAi_PreferredTarget, "ABioAiController targets (LE2)");
// the solo test mode (SoloLE2.cpp; SFXGame_classes.h / Engine_classes.h LE2)
constexpr size_t Controller_MoveTarget = 0x02D0;                    // AActor*
constexpr size_t BioPawn_FlagsA90 = 0x0A90;
constexpr uint32_t BioPawn_bIsStealthed = 0x00000008;               // in BioPawn_FlagsA90; what the native IsInvisible returns
constexpr size_t Pawn_CylinderComponent = 0x0460;                   // UCylinderComponent*
constexpr size_t CylinderComponent_CollisionHeight = 0x0228;        // float
constexpr size_t PlayerController_CurrentCustomAction = 0x0B88;     // byte, ASFXPlayerController (0 = none)
static_assert(Pawn_CylinderComponent == Pawn_Mesh + 8, "SDK LE2 APawn.Mesh, CylinderComponent");
constexpr size_t Weapon_MeleePowerName = 0x06B8;                    // FName, ASFXWeapon
constexpr size_t Controller_Flags2B0 = 0x02B0;          // v0.19.174: AController bitfield (Engine_classes.h LE2)
constexpr uint32_t Controller_bIsPlayer = 0x00000001;   // bIsPlayer: Vehicle.CanEnterVehicle needs it
// v0.21.66: AController.bFire (byte, CPF_Input; Engine_classes.h LE2 0x02B4). BioPawn.Tick (SFXGame.txt #8187) stops a human-controlled
// pawn's fire whenever its Controller.bFire is 0: the shoot probe holds it at 1 until its StopFire
constexpr size_t Controller_bFire = 0x02B4;
static_assert(Controller_bFire == Controller_Flags2B0 + 4, "SDK LE2 AController.bFire follows the 0x2B0 bitfield");
static_assert(Pawn_Health == 0x0570 && Pawn_HealthMax == Pawn_Health + 4 && Pawn_DrivenVehicle < Pawn_Health, "SDK LE2 APawn.Health");
// v0.19.175 (other players' cover): ABioPawn's cover fields (SFXGame_classes.h LE2), ACoverLink and AWorldInfo.CoverList
// (Engine_classes.h LE2). Enums (Engine.txt CoverLink): ECoverType CT_None/Standing/MidLevel, ECoverAction 0-10 (Default, BlindLeft,
// BlindRight, LeanLeft, LeanRight, PopUp, BlindUp, PeekLeft, PeekRight, PeekUp, SwatTurn).
constexpr size_t BioPawn_CurrentLink    = 0x08AC;   // ACoverLink*
constexpr size_t BioPawn_CurrentSlotIdx = 0x09C0;   // int
constexpr size_t BioPawn_CoverType      = 0x0AA2;   // byte ECoverType
constexpr size_t BioPawn_CoverAction    = 0x0AA3;   // byte ECoverAction
constexpr size_t WorldInfo_CoverList    = 0x06E4;   // ACoverLink* (the first; NextCoverLink chains them)
constexpr size_t CoverLink_Slots        = 0x038C;   // TArray<FCoverSlot>
constexpr size_t CoverLink_NextCoverLink = 0x03EC;  // ACoverLink*
// v0.19.177 (QA 001279: a copy in cover, IsInCover() 1, showed no cover pose): the rest of ABioPawn's cover state, for `cover watch`
constexpr size_t BioPawn_LeftSlotIdx = 0x09CC, BioPawn_RightSlotIdx = 0x09D0, BioPawn_CurrentSlotPct = 0x09D4;
constexpr size_t BioPawn_ActionState = 0x0A9D, BioPawn_CurrentSlotDirection = 0x0AA0, BioPawn_CoverDirection = 0x0AA1;
constexpr uint32_t BioPawn_bWasInCover = 0x00001000, BioPawn_bIsInStationaryCover = 0x00002000;   // in BioPawn_FlagsA94
constexpr uint8_t CoverType_Standing = 1, CoverType_MidLevel = 2;
constexpr uint8_t CoverAction_Max = 10;
static_assert(BioPawn_CoverAction == BioPawn_CoverType + 1 && BioPawn_CurrentSlotIdx > BioPawn_CurrentLink, "SDK LE2 ABioPawn cover");
static_assert(CoverLink_NextCoverLink > CoverLink_Slots && WorldInfo_CoverList == 0x06E4,"SDK LE2 ACoverLink / CoverList");
// v0.19.176 (the planet a client probed keeps its minerals on the host's map): SFXGameModeOrbital, BioSeqAct_OrbitalGame (its
// GetGameData), BioPlanet and SFXPlanetFeature (SFXGame_classes.h LE2). SFXGameModeOrbital.EndImpact (SFXGame.txt #25172ff) takes
// each feature's ScaledAmount down and saves pos = (ProbeTargetLocation - Planet.Location) / 5.5 << Planet.Rotation through
// ShowProbeImpactVFX -> BioPlanet.SaveProbeImpact(SphereToPlanePos(pos, 100)); BioPlanet.LoadPlanetData replays saved impacts.
constexpr size_t Orbital_ProbeTargetLocation = 0x0204;   // FVector
constexpr size_t Orbital_Flags2E0 = 0x02E0;
constexpr uint32_t Orbital_bScanning = 0x00000001, Orbital_bImpactActive = 0x00000010;
constexpr size_t OrbitalGame_Planet = 0x0190;          // AInterpActor* (the planet actor on the map)
constexpr size_t OrbitalGame_CurrentPlanet = 0x0250;   // UBioPlanet*
constexpr size_t BioPlanet_Flags1A8 = 0x01A8;
constexpr uint32_t BioPlanet_bInitialized = 0x00000002;
static_assert(Orbital_ProbeTargetLocation == 0x0204 && OrbitalGame_CurrentPlanet == 0x0250 && BioPlanet_Flags1A8 == 0x01A8,
              "SDK LE2 orbital scanner");
constexpr uint32_t Actor_bCanBeDamaged = 0x00100000;     // v0.19.162: AActor.bCanBeDamaged (Actor_Flags27C, Engine_classes.h LE2)
constexpr size_t Controller_PRI      = 0x029C;          // v0.19.169: AController.PlayerReplicationInfo (Engine_classes.h LE2)
constexpr size_t PRI_Flags360        = 0x0360;          // v0.19.169: APlayerReplicationInfo bitfield (Engine_classes.h LE2)
constexpr uint32_t PRI_bOnlySpectator = 0x00000008;     // bOnlySpectator: PlayerController.Possess does nothing while it is set
constexpr size_t Actor_LifeSpan      = 0x0248;          // v0.19.168: AActor.LifeSpan (float; Pawn.Dying sets 25 s, Engine_classes.h LE2)
constexpr size_t ZoneInfo_KillZ      = 0x0294;          // v0.19.162: AZoneInfo.KillZ (float; AWorldInfo is a ZoneInfo, Engine_classes.h LE2)
// v0.21.2 (people session 13 Nov, A5: lava did nothing to a co-op Hammerhead): AActor.PhysicsVolume and APhysicsVolume's pain
// (Engine_classes.h LE2). N7 Shipwreck's lava is PhysicsVolumes with bPainCausing, DamagePerSec 150 (SFXDamageType_Explosion);
// its pits 10000000 (DmgType_Fell) (BioD_N7Shipwreck.txt #8446-).
constexpr size_t Actor_PhysicsVolume        = 0x01E0;
constexpr size_t PhysicsVolume_DamagePerSec = 0x0300;   // float
constexpr size_t PhysicsVolume_Flags318     = 0x0318;
constexpr uint32_t PhysicsVolume_bPainCausing = 0x00000002;
static_assert(Actor_PhysicsVolume < Actor_Location + 0x100 && PhysicsVolume_Flags318 == PhysicsVolume_DamagePerSec + 0x18, "SDK LE2 PhysicsVolume");
// v0.19.115 (O6): ASFXPawn_Player.HitShake (FScreenShakeStruct 0x70; SFXGame_classes.h LE2), what PlayHit shakes our camera with
constexpr size_t PawnPlayer_HitShake = 0x0CB4;
constexpr size_t ScreenShake_Size    = 0x0070;
static_assert(Vehicle_Driver > Pawn_Weapon, "AVehicle.Driver (LE2)");
// v0.21.290: AController::UpdatePawnRotation (exe+0x497340) turns the pawn to FocalPosition unless it is (0, 0, 0), after taking Focus' place into it
constexpr size_t Controller_FocalPosition = 0x0310;  // FBasedPosition: FVector Position first, AActor* Base at +0x30
constexpr size_t Controller_FocalBase = 0x0340;
constexpr size_t Controller_Focus = 0x0348;          // AActor*
constexpr size_t Controller_Pawn    = 0x0294;      // AController (LE2's first field; LE3 0x3BC)
constexpr size_t PlayerController_PlayerInput = 0x06F8;   // APlayerController.PlayerInput (Engine_classes.h; v0.19.53)
constexpr size_t PC_PlayerCamera    = 0x06A0;      // APlayerController
constexpr size_t PC_ViewTarget      = 0x06B8;      // v0.19.67 (ME3 v0.18.28 A1 back-port): APlayerController.ViewTarget (Engine_classes.h LE2)
constexpr size_t Camera_FadeAmount  = 0x04FC;      // v0.19.67: ACamera.FadeAmount (the HUD draws at 1 - FadeAmount)
static_assert(PC_ViewTarget == PC_PlayerCamera + 0x18 && Camera_FadeAmount == 0x4FC, "PlayerController.ViewTarget / Camera.FadeAmount (LE2)");
constexpr size_t Camera_CameraCachePOV = 0x0464;   // ACamera.CameraCache (FTCameraCache: POV at +0, Engine_structs.h)
constexpr size_t WorldInfo_PawnList = 0x06DC;      // AWorldInfo
constexpr size_t InvManager_InventoryChain = 0x029C;   // AInventoryManager
constexpr size_t Inventory_Next     = 0x02C4;      // AInventory.Inventory (linked list)
// v0.19.138 (heavy weapons, research; SDK LE2 SFXGame_classes.h ASFXWeapon): MagSize (FScaledFloat 0x400, Value +0x20), AmmoUsedCount,
// AnimType (EWeaponAnimType: 0 Pistol .. 3 Sniper, 4 GrenadeLauncher, 5 MissileLauncher, 6 NukeLauncher, 7 ParticleBeam, 8 RepulsorBeam)
constexpr size_t SFXWeapon_MagSizeValue  = 0x0420;
constexpr size_t SFXWeapon_AmmoUsedCount = 0x090C;
constexpr size_t SFXWeapon_AnimType      = 0x096C;
static_assert(SFXWeapon_MagSizeValue == 0x400 + 0x20 && SFXWeapon_AmmoUsedCount == 0x90C && SFXWeapon_AnimType == 0x96C, "ASFXWeapon (LE2)");

// --- SFXGame.BioPlayerController / SFXGameModeManager (SFXGame_classes.h) ------------------------------------
constexpr size_t BioPC_GameModeManager2 = 0x0A68;  // USFXGameModeManager*
// v0.21.177 (me2-qa 003445): USFXGameModeManager.GameModes (0x70, indexed by EGameModes) / CurrentMode (0xB8); USFXGameModeBase
// bIsActive (0xC8 bit 0x2) / Priority (0xCC) (LE2 SDK SFXGame_classes.h)
constexpr size_t GameModeMgr_Modes = 0x0070;
constexpr size_t GameModeMgr_CurrentMode = 0x00B8;
constexpr size_t GameModeBase_Flags = 0x00C8;
constexpr uint32_t GameModeBase_bIsActive = 0x2u;
constexpr size_t GameModeBase_Priority = 0x00CC;
static_assert(GameModeMgr_Modes == 0x70 && GameModeMgr_CurrentMode == 0xB8 && GameModeBase_Flags == 0xC8 && GameModeBase_Priority == 0xCC, "SFXGameModeManager layout (LE2)");
constexpr size_t BioPC_bMine = 0x0B85;             // v0.21.3: byte bMine (CPF_Input, `Button bMine`, PC_VehicleMine; SFXGame_classes.h LE2)
static_assert(BioPC_bMine > BioPC_GameModeManager2, "BioPlayerController.bMine (LE2)");
// v0.21.4 (me2-qa 001369: the mine button was cleared 15 ms in): SFXVehicleHover's mining state and SFXMiningNode (SFXGame_classes.h,
// Engine_classes.h LE2): the tick fails at once without a node within Radius or off the ground, sets bMiningFailed and clears bMine
constexpr size_t SVehicle_Flags7AC          = 0x07AC;
constexpr uint32_t SVehicle_bVehicleOnGround = 0x00000008;
constexpr size_t Hover_CurrentMiningNode    = 0x0890;
constexpr size_t Hover_TotalMiningTime      = 0x0918;   // float
constexpr size_t Hover_Flags93C             = 0x093C;
constexpr uint32_t Hover_bMiningFailed      = 0x00000010;
constexpr size_t MiningNode_Radius          = 0x02A4;   // float
constexpr size_t MiningNode_Duration        = 0x02A8;   // float
constexpr size_t MiningNode_Flags2AC        = 0x02AC;
constexpr uint32_t MiningNode_bAlreadyMined = 0x00000001;
static_assert(Hover_CurrentMiningNode > SVehicle_Flags7AC && MiningNode_Flags2AC == MiningNode_Duration + 4, "SDK LE2 mining");
constexpr size_t GameModeManager_GameModes = 0x0070;
// v0.19.147 (the user 11 Nov ~16:25: where the host is on the galaxy map; SDK LE2 SFXGame_classes.h): USFXGameModeGalaxy.GalaxyCam
// (also SFXGameModeOrbital, its subclass), UBioCameraBehaviorGalaxy's current map objects and m_nCurrentState (1 galaxy, 2 cluster,
// 3 system, 4 planet, 5 planet scan; SFXGame.txt BuyProbes #24938 uses 3 at the depot, the GUI hides the mouse in 5),
// USFXGalaxyMapObject.DisplayName (a string ref)
constexpr size_t GameModeGalaxy_GalaxyCam   = 0x00D0;
constexpr size_t GalaxyCam_GalaxyMap        = 0x0408;
constexpr size_t GalaxyCam_CurrentCluster   = 0x0410;
constexpr size_t GalaxyCam_CurrentSystem    = 0x0418;
constexpr size_t GalaxyCam_CurrentPlanet    = 0x0420;
constexpr size_t GalaxyCam_CurrentState     = 0x0538;
constexpr size_t GalaxyMapObject_DisplayName = 0x007C;
constexpr size_t GalaxyMapObject_TableID     = 0x0078;   // v0.19.151 (probe galaxy objects): int TableID (transient)
constexpr size_t BioPlanet_MapName           = 0x00C0;   // v0.19.154 (probe galaxy landblock; SDK LE2 UBioPlanet): FString MapName, used natively
// v0.19.155 (probe galaxy landblock; SDK LE2 SFXGame_classes.h UBioSeqEvt_GalaxyMap): the map's event name ("PlanetLanding", ...) and its
// parameter (BioD_Nor_103CIC GalaxyMap.BioSeqEvt_GalaxyMap_5 = PlanetLanding)
constexpr size_t GalaxyMapEvt_sEvent         = 0x0128;   // FString
constexpr size_t GalaxyMapEvt_EventParameter = 0x0138;   // FName
// v0.21.333 (D18; SDK LE2 SFXGame_classes.h, Engine_classes.h): the planet's number (cluster * 10000 + system * 100 + planet), which the
// native landing (+0x9FA3E0) writes to the plot int Active_World before it fires PlanetLanding with the planet's MapName
constexpr size_t GalaxyCam_ActiveWorld       = 0x0560;   // int m_nActiveWorld
constexpr size_t BioPlanet_ActiveWorld       = 0x01A4;   // int
constexpr size_t SeqVarName_NameValue        = 0x0090;   // USeqVar_Name: FName
// v0.19.149 (probe galaxy; SDK LE2 SFXGame_classes.h): UBioPlanet.Features, USFXPlanetFeature's amounts and types
constexpr size_t BioPlanet_Features          = 0x00B0;   // TArray<USFXPlanetFeature*>
// v0.19.150 (probe galaxy objects|orbit; SDK LE2 SFXGame_classes.h UBioCameraBehaviorGalaxy): the system view's actors and selection
constexpr size_t GalaxyCam_DynamicObjects    = 0x02BC;   // TArray<AActor*>
constexpr size_t GalaxyCam_CenterObject      = 0x0428;
constexpr size_t GalaxyCam_CrossHairObject   = 0x0430;
constexpr size_t GalaxyCam_CameraObject      = 0x0438;
constexpr size_t GalaxyCam_SelectedObject    = 0x0448;
constexpr size_t GalaxyCam_SelectedPlanet    = 0x0460;
static_assert(GalaxyCam_SelectedPlanet - GalaxyCam_CenterObject == 0x38, "BioCameraBehaviorGalaxy selection (LE2)");
// v0.21.69 (B3, probe galaxy buyfuel; SDK LE2 SFXGame_classes.h): BioCameraBehaviorGalaxy.m_pDepotObject (AActor*, transient), the
// system's fuel depot; SFXInventoryManager.CurrentFuel (float). SFXGameModeGalaxy.BuyFuel needs m_nCurrentState 3 and the depot selected
constexpr size_t GalaxyCam_DepotObject       = 0x0488;
static_assert(GalaxyCam_DepotObject - GalaxyCam_SelectedObject == 0x40, "BioCameraBehaviorGalaxy depot (LE2)");
constexpr size_t SFXInventoryManager_CurrentFuel = 0x0320;
// v0.21.130 (me2-qa, the 15 Dec #2 repro: probe galaxy cluster|stick|state; SDK LE2 SFXGame_classes.h UBioCameraBehaviorGalaxy,
// UBioSFHandler_GalaxyMap / _PCGalaxyMap): the ship's wanted direction and speed, the selected cluster/system, the system's relay;
// the handler's left stick (the gamepad path, BioSFHandler_GalaxyMap.HandleInputEvent #18374) and the PC handler's mouse flags
constexpr size_t GalaxyCam_ShipDesiredDirection = 0x03CC;   // FVector
constexpr size_t GalaxyCam_SelectedCluster      = 0x0450;
constexpr size_t GalaxyCam_SelectedSystem       = 0x0458;
constexpr size_t GalaxyCam_MassRelayObject      = 0x0478;
constexpr size_t GalaxyCam_ShipMovementSpeed    = 0x0518;   // float m_fShipCurrentMovementSpeed
static_assert(GalaxyCam_SelectedSystem - GalaxyCam_SelectedObject == 0x10 && GalaxyCam_MassRelayObject + 0x10 == GalaxyCam_DepotObject &&
              GalaxyCam_ShipMovementSpeed + 0x20 == GalaxyCam_CurrentState, "BioCameraBehaviorGalaxy ship (LE2)");
constexpr size_t GalaxyHandler_LeftStickX = 0x00A0;   // float (UBioSFHandler_GalaxyMap)
constexpr size_t GalaxyHandler_LeftStickY = 0x00A4;
constexpr size_t PCGalaxyHandler_Flags    = 0x00AC;   // UBioSFHandler_PCGalaxyMap: bMoveToMouse 0x1, bMouseMovementEnabled 0x2
static_assert(GalaxyHandler_LeftStickY == GalaxyHandler_LeftStickX + 4 && PCGalaxyHandler_Flags == 0x00AC, "BioSFHandler_GalaxyMap (LE2)");
// v0.21.69 (D2, StateNetLE2 obj.*; SDK LE2 Engine_classes.h AActor, SFXGame_classes.h): AActor.ActorType (UBioBaseComponent*),
// ABioArtPlaceable.m_oBehavior (UBioArtPlaceableBehavior*), UBioArtPlaceableType.m_nmDestroyedState (FName),
// UBioArtPlaceableBehavior.m_nmLastState (FName, transient). BioArtPlaceable.IsDestroyed (SFXGame.txt #2660) compares the last two.
constexpr size_t Actor_ActorType                 = 0x0190;
constexpr size_t BioArtPlaceable_Behavior        = 0x032C;
constexpr size_t BioArtPlaceableType_DestroyedState = 0x00C0;
constexpr size_t BioArtPlaceableBehavior_LastState  = 0x01D4;
static_assert(BioArtPlaceable_Behavior == 0x032C && Actor_ActorType == 0x0190, "BioArtPlaceable (LE2)");
// v0.21.70 (D2, me2-qa 002289: Omega's exploding barrels are BioPhysicsActors from the BioDpl_Dyn explosive prefabs, not
// BioArtPlaceables; Legion's hubs too): ABioPhysicsActor.m_fHealth / m_fCurrentHealth (floats, SDK LE2 SFXGame_classes.h);
// BioPhysicsActor.TakeDamage lowers the current one while above 0 (SFXGame.txt #11866)
constexpr size_t BioPhysicsActor_Health        = 0x03C8;
constexpr size_t BioPhysicsActor_CurrentHealth = 0x03CC;
static_assert(BioPhysicsActor_CurrentHealth - BioPhysicsActor_Health == 4, "BioPhysicsActor (LE2)");
// v0.21.71 (D2, me2-qa 002300): USeqEvent_TakeDamage.DamageThreshold (float; SDK LE2 Engine_classes.h: DamageTypes 0x0128,
// IgnoreDamageTypes 0x0138, oDamagedActor 0x0154, MinDamageAmount 0x015C, DamageThreshold 0x0160, CurrentDamage 0x0164)
constexpr size_t SeqEventTakeDamage_DamageThreshold = 0x0160;
static_assert(SeqEventTakeDamage_DamageThreshold == 0x015C + 4, "SeqEvent_TakeDamage (LE2)");
constexpr size_t PlanetFeature_Amount        = 0x00D4;   // float
constexpr size_t PlanetFeature_ScaledAmount  = 0x00E0;   // int (transient)
constexpr size_t PlanetFeature_FeatureType   = 0x00E4;   // byte EFeatureType
constexpr size_t PlanetFeature_MineralType   = 0x00E5;   // byte EMineralType
static_assert(PlanetFeature_ScaledAmount - PlanetFeature_Amount == 0x0C, "SFXPlanetFeature (LE2)");
static_assert(GalaxyCam_CurrentPlanet - GalaxyCam_GalaxyMap == 0x18 && GalaxyCam_CurrentState == 0x0538, "BioCameraBehaviorGalaxy (LE2)");
constexpr size_t GameModeManager_CurrentMode = 0x00B8;   // EGameModes (LE2 numbering, PORT_LE1_LE2.md: 0 Default,
                                                         // 1 PowerWheel, 2 WeaponWheel, 3 Command, 4 Vehicle,
                                                         // 5 Conversation, 6 Cinematic, 7 GUI, 8 Movie, 9 Galaxy,
                                                         // 10 Orbital, 11 Photo, 12 Cheat; unverified)

// --- Stage 1 probes (v0.16.1; Engine_classes.h / SFXGame_classes.h / SFXGame_structs.h, LE2) --------------------
constexpr size_t Actor_Modules      = 0x0070;      // TArray<USFXModule*>
// v0.19.124 (O2): USFXModule_Locomotion (SFXGame_classes.h LE2) CurrentState byte (1 start, 2 idle, 3 moving, 4 stop, 5 turn: its
// native update, RVA 0xb9e690 of the 8 Nov image)
constexpr size_t LocomotionModule_CurrentState = 0x00F8;
constexpr size_t LocomotionModule_DesiredRotation = 0x006C;   // FRotator PawnDesiredRotation (v0.21.289)
constexpr size_t LocomotionModule_Acceleration = 0x0078;      // FVector PawnAcceleration
constexpr size_t Pawn_DesiredSpeed = 0x04E0;                  // float (APawn): 1 in Default__Pawn, 0 in Default__BioPawn
static_assert(LocomotionModule_CurrentState == 0xF8, "SDK LE2 USFXModule_Locomotion");
constexpr size_t WorldInfo_StreamingLevels = 0x0400;   // TArray<ULevelStreaming*>
constexpr size_t WorldInfo_Pauser   = 0x0684;      // APlayerReplicationInfo*
constexpr size_t WorldInfo_Game     = 0x06C4;      // AGameInfo* Game (v0.19.33; the host's SFXGame / BioSPGame)
constexpr size_t WorldInfo_Flags7D8 = 0x07D8;
constexpr uint32_t WorldInfo_bPlayersOnly        = 0x00000080;   // LE3: 0x400 at 0x7C0
constexpr uint32_t WorldInfo_bPlayersOnlyPending = 0x00000100;
constexpr size_t LevelStreaming_PackageName = 0x0098;  // FName
constexpr size_t LevelStreaming_LoadedLevel = 0x00A0;  // ULevel*
constexpr size_t LevelStreaming_Flags       = 0x00CC;
constexpr uint32_t LevelStreaming_bIsVisible             = 0x00000001;
constexpr uint32_t LevelStreaming_bHasLoadRequestPending = 0x00000020;   // LE3 0x4
constexpr uint32_t LevelStreaming_bShouldBeLoaded        = 0x00000800;   // LE3 0x200
constexpr uint32_t LevelStreaming_bShouldBeVisible       = 0x00001000;   // LE3 0x400
constexpr size_t BioWorldInfo_PlayerSquad = 0x0A24;          // ABioPlayerSquad* m_playerSquad
// v0.21.95: ABioPlayerSquad.m_bCombatEnabled (SDK LE2 SFXGame_classes.h: 0x03F4 bit 0x2; BioSeqAct_NonCombatArea writes it)
constexpr size_t PlayerSquad_CombatFlags = 0x03F4;
constexpr uint32_t PlayerSquad_bCombatEnabled = 0x00000002;
constexpr size_t BioWorldInfo_GlobalVariables = 0x0A34;      // UBioGlobalVariableTable*
// v0.19.71 (the squad menu's outfits): UBioSFHandler_PartySelection (SDK LE2 SFXGame_classes.h / _structs.h): its config lists
// lstMemberInfo (FPartySelectMemberInfo, 0x58: Tag 0x00, AppearanceLabel 0x38) and lstAppearances (FAdditionalAppearanceInfo,
// 0x10: Tag 0x00, AddAppearance 0x08, PlotFlag 0x0C), read from its class default object.
constexpr size_t PartySelect_lstMemberInfo = 0x009C;
constexpr size_t PartySelect_lstAppearances = 0x00AC;
constexpr size_t PartyMember_Stride = 0x58, PartyMember_Tag = 0x00, PartyMember_AppearanceLabel = 0x38;
constexpr size_t AddAppearance_Stride = 0x10, AddAppearance_Tag = 0x00, AddAppearance_Value = 0x08, AddAppearance_PlotFlag = 0x0C;
static_assert(PartySelect_lstAppearances == PartySelect_lstMemberInfo + 0x10 && PartyMember_AppearanceLabel == 0x38 && AddAppearance_PlotFlag == 0x0C, "BioSFHandler_PartySelection lists (LE2)");
constexpr size_t BioWorldInfo_CurrentConversation = 0x0A4C;  // UBioConversation* m_oCurrentConversation (no controller in LE2)
constexpr size_t BioWorldInfo_FlagsB0C = 0x0B0C;
constexpr uint32_t BioWorldInfo_bPausedByFocusLoss = 0x00000400;
// v0.21.268 (F4284-1), MassEffect2.exe 2.0.0.48602, read in the image: the window procedure's WM_ACTIVATEAPP case (0x97ca15) writes AppActive
// and calls the sound device's slot 0x338 (posts the Wwise event 'Game_Mute') or 0x340 ('Game_UnMute')
constexpr uintptr_t RVA_AppActive = 0x1b64718;               // int: our program is the active one
constexpr uintptr_t RVA_WwiseDeviceVtable = 0x11f1098;       // UWwiseAudioDevice's class table
constexpr uintptr_t RVA_WwiseGameMute = 0x8ef790;
constexpr uintptr_t RVA_WwiseGameUnMute = 0x8ef7f0;
constexpr uintptr_t RVA_GEngine = 0x175ef28;
constexpr size_t WwiseDevice_SlotMute = 0x338, WwiseDevice_SlotUnMute = 0x340;
constexpr size_t Engine_Client = 0x798;                      // UClient*
constexpr size_t Client_SlotGetAudioDevice = 0x2E8;
constexpr size_t WwiseDevice_Flags330 = 0x330;               // bit 0: running (the device posts 'Game_Pause'/'Game_Resume' when it changes, 0x8eb7a0)
constexpr size_t BioPawn_Squad = 0x0834;                     // ABioBaseSquad*
// v0.21.247 (F4127-1): what BioPawn.IsHostile goes by (native, exe+0xaa4c00): the pawn's FactionClass, else its squad's SquadFaction, else not hostile
constexpr size_t BioPawn_FactionClass = 0x0770;              // UClass* (ABioPawn; OldFactionClass follows)
constexpr size_t BioBaseSquad_SquadFaction = 0x02BC;         // UClass* (ABioBaseSquad)
static_assert(BioPawn_FactionClass == 0x770 && BioBaseSquad_SquadFaction == 0x2BC, "ABioPawn.FactionClass / ABioBaseSquad.SquadFaction (LE2)");
constexpr size_t BioPawn_Behavior = 0x083C;                  // UBioPawnBehavior* m_oBehavior
// v0.21.73 (C2, `cover key`): UBioEpicPawnBehavior.m_eCurrentActionState (EActionStateVariable: 0 explore, 1 combat), SDK LE2
// SFXGame_classes.h; ABioPlayerController's flag word (CoverRespectsRotation 0x40)
constexpr size_t BioPawnBehavior_ActionState = 0x01B0;
constexpr size_t BioPlayerController_FlagsB7C = 0x0B7C;
constexpr size_t BioPC_CurrentOrder = 0x09A0, PlayerOrder_Power = 0x0024;   // v0.21.90: FPlayerOrder m_currentOrder, its nmPower (SDK LE2)
constexpr size_t PlayerOrder_Target = 0x002C;                 // v0.21.92: AActor* oTarget
constexpr uint32_t BioPC_CoverRespectsRotation = 0x00000040;
constexpr size_t BioPawn_PowerManager = 0x090C;              // USFXPowerManager*
constexpr uint32_t BioPawn_bAutoLookAtPlayer = 0x00000004, BioPawn_bDisableLookAtNotice = 0x00000008;   // v0.21.288, in BioPawn_FlagsA94 (SDK LE2 ABioPawn)
constexpr size_t BioPawn_FlagsA94 = 0x0A94;
constexpr uint32_t BioPawn_bIsDead = 0x20000000;
constexpr uint32_t BioPawn_bDeathPowerUsed = 0x40000000;   // m_bDeathPowerUsed (SDK LE2, FlagsA94): state Downed sets it, no script clears it
constexpr size_t BioBaseSquad_Members = 0x028C;              // TArray<FMemberData>
constexpr size_t MemberData_SquadMember = 0x0018;            // APawn*
constexpr size_t MemberData_Size = 0x003C;                   // array stride (confirmed in game 2026-10-17: 0x40 reads garbage)
constexpr size_t SFXAI_EnabledFlags = 0x0644;                // int m_nEnabledFlags (SFXAI_NativeBase)
constexpr int32_t AIRequester_Coop = 64;                     // LE2 bits 1-16 are the game's (SFXGame_classes.h CONST_ENABLE_AI_*)
constexpr size_t ModuleDamage_Flags128 = 0x0128;             // v0.21.88: USFXModule_Damage flag word; bIsDead 0x8 (002476: health 0 without it, and Pawn.IsDead said no)
constexpr uint32_t ModuleDamage_bIsDead = 0x00000008;
constexpr size_t ModuleDamage_CurrentHealth = 0x0118;        // float (USFXModule_Damage)
// v0.21.100 (me2-qa 002704): MaxHealth (FScaledFloat at 0x6C, its Value +0x20; SFXGame_structs.h FScaledFloat). A Hammerhead
// (SFXVehicleHover) keeps its health here too (SFXVehicleHover.TakeDamage, ME2 dump SFXGame.txt #32039): Pawn.Health never moves
constexpr size_t ModuleDamage_MaxHealthValue = 0x006C + 0x20;
static_assert(ModuleDamage_MaxHealthValue == 0x008C && ModuleDamage_MaxHealthValue < ModuleDamage_CurrentHealth, "USFXModule_Damage.MaxHealth.Value (LE2)");
constexpr size_t Shield_CurrentShields = 0x03E0;             // float (ASFXShield_Base)
// v0.19.94 (3 Nov C2): the regen delay ApplyDamage restarts (SFXGame.txt #31513: ShieldRegenTimer = GetShieldRegenDelay())
constexpr size_t Shield_RegenTimer     = 0x03DC;             // float, transient (ASFXShield_Base)
static_assert(Shield_RegenTimer + 4 == Shield_CurrentShields, "ShieldRegenTimer, CurrentShields (LE2 SDK)");
// v0.21.233: MaxShields (FScaledFloat at 0x300, its Value +0x20; ASFXShield_Base, SFXGame_classes.h LE2)
constexpr size_t Shield_MaxShieldsValue = 0x0300 + 0x20;
static_assert(Shield_MaxShieldsValue == 0x0320 && Shield_MaxShieldsValue < Shield_RegenTimer, "ASFXShield_Base.MaxShields.Value (LE2)");
// v0.19.10 (overnight Track 3 item 7, the slow co-op regen): USFXModule_DamageParty (SFXGame_classes.h LE2). Its Regen()
// (SFXGame dump) adds MaxHealth * HealthRegenRate * DeltaTime each tick while bHealthRegenerates and no shield's
// ShieldRegenTimer runs; HealthRegenTimeout is not read there. TimeLastHurt = WorldInfo.TimeSeconds of the last
// ApplyDamageToHealth.
constexpr size_t DamageParty_HealthRegenRate = 0x012C;       // float (default 0.5: a full bar in 2 s)
constexpr size_t DamageParty_TimeLastHurt = 0x0134;          // float (CPF_Transient)
constexpr size_t DamageParty_Flags138 = 0x0138;
constexpr uint32_t DamageParty_bHealthRegenerates = 0x00000001;
static_assert(DamageParty_HealthRegenRate == 0x012C && DamageParty_TimeLastHurt == 0x0134 && DamageParty_Flags138 == 0x0138 &&
              ModuleDamage_CurrentHealth == 0x0118, "SDK LE2 USFXModule_DamageParty");
// v0.19.13 (Cowork's WORKLIST_0400 Q1): Grunt refilled in 3.5 s during the co-op wait. A squadmate's regen talent is a game
// effect: SFXGameEffect_Regeneration.OnUpdate (SFXGame dump) adds EffectValue * dt to the damage module's CurrentHealth
// outside SFXModule_DamageParty's regen. USFXModule_GameEffectManager (SFXGame_classes.h LE2) GameEffects; USFXGameEffect
// Owner / EffectValue.
constexpr size_t GameEffectManager_GameEffects = 0x006C;     // TArray<USFXGameEffect*>
constexpr size_t GameEffect_Owner = 0x0060;                  // AActor*
constexpr size_t GameEffect_EffectValue = 0x0088;            // float (Regeneration: health a second)
static_assert(GameEffectManager_GameEffects == 0x006C && GameEffect_Owner == 0x0060 && GameEffect_EffectValue == 0x0088,
              "SDK LE2 USFXModule_GameEffectManager / USFXGameEffect");
// v0.19.17 (WORKLIST_2026-10-27 item 2): Grunt's regen is not a Regeneration effect: SFXPowerScript_GruntPassive.
// ApplyGlobalBonus (BioH_Grunt_00 dump) applies a permanent SFXGameEffect_HealOverTime (category GruntPassive, value
// HealthRegen 20/30/40/40 a second); its OnUpdate adds EffectValue * dt to CurrentHealth. The same class is also the krogan
// rage heal (SFXCustomAction_BovineFortitude, temporary): only permanent ones are held. USFXGameEffect Category /
// DurationType; SFXGameEffect.EDurationType Instant 0, Temporary 1, Permanent 2 (SFXGame dump).
constexpr size_t GameEffect_Category = 0x0070;               // FName
constexpr size_t GameEffect_DurationType = 0x0090;           // uint8 EDurationType
constexpr uint8_t GameEffect_DurationPermanent = 2;
static_assert(GameEffect_Category == 0x0070 && GameEffect_DurationType == 0x0090, "SDK LE2 USFXGameEffect Category / DurationType");
// v0.19.12 (overnight Track 3 item 1, loot through the host): ME2's pickups (credits, salvage eezo/palladium/iridium/
// platinum, medi-gel, heavy ammo, probes) are actors with a USFXTreasureUseModule (SFXGame_classes.h LE2; USFXModule.Owner
// in Engine_classes.h LE2). Its OnUsed(User) (SFXGame dump) ignores User: AwardResource(TreasureType, ..., ResourcePercent)
// into the world's inventory, then ResourcePercent = 0 and SetTargetable(false). Shepard's Use calls it as a script
// delegate (SFXGameModeDefault.Used -> __OnUsed__Delegate): never through ProcessEvent.
constexpr size_t SFXModule_Owner = 0x0060;                   // AActor* (CPF_Transient)
constexpr size_t SelectionModule_Flags = 0x00A4;             // USFXSelectionModule bits
constexpr uint32_t SelectionModule_bTargetable = 0x00000001;
constexpr size_t SimpleUse_UseRange = 0x00B8;                // float fUseRange (USFXSimpleUseModule; v0.21.190 cooptest use)
static_assert(SimpleUse_UseRange == 0x00B8, "SDK LE2 USFXSimpleUseModule.fUseRange");
constexpr size_t TreasureUse_ResourcePercent = 0x00BC;       // int (0: taken)
constexpr size_t TreasureUse_TreasureType = 0x00C0;          // byte ETreasureType: 0 ammo, 1 medi-gel, 2 credits, 3 eezo,
                                                             // 4 palladium, 5 iridium, 6 platinum, 7 probes
static_assert(SFXModule_Owner == 0x0060 && SelectionModule_Flags == 0x00A4 && TreasureUse_ResourcePercent == 0x00BC &&
              TreasureUse_TreasureType == 0x00C0, "SDK LE2 USFXTreasureUseModule");
// v0.19.11 (overnight Track 3 item 8, ME3 v0.18.18 N3): UBioSFHandler_BlackScreen (SFXGame_classes.h LE2): the same
// fields as ME3's at other offsets; enum BlackScreenDisplayModes 0 None, 1 TurnBlackOn, 2 TurnBlackOff, 3 FadeToBlack,
// 4 FadeFromBlack. Hide(bWithFade) is native here (one parameter; ME3's has a FadeTime too).
constexpr size_t BlackScreen_CurrentAlpha = 0x00AC;          // float m_CurrentAlpha, 0 clear .. 1 black
constexpr size_t BlackScreen_DisplayMode = 0x00B8;           // byte m_eDisplayMode
static_assert(BlackScreen_CurrentAlpha == 0x00AC && BlackScreen_DisplayMode == 0x00B8, "SDK LE2 UBioSFHandler_BlackScreen");
// v0.19.13 (overnight Track 3 item 4, ME3's MissionIntro hard hold): the squad selection screen. UBioSFHandler (Engine_classes.h
// LE2) oPanel; UBioSFHandler_PartySelection (SFXGame_classes.h LE2) lstMemberInfo, m_nPartyMember1/2 (indices into
// lstMemberInfo, -1 none); FPartySelectMemberInfo (SFXGame_structs.h LE2, 0x58) Tag / InPartyLabel. The ME2 dump's script:
// HandleEvent(2) stores the pick and opens the confirm box (ConfirmParty); the box calls FinalizeParty(bAPressed, nContext)
// through its native input delegate; FinalizeParty(true) sets the InParty plot bools and ExitScreen()s, false is the
// game's own Cancel (oPanel.InvokeMethod("CancelSelection")).
constexpr size_t SFHandler_Panel = 0x0080;                   // UBioSFPanel*
// v0.21.175 (me2-qa 003438): UBioSFManager.m_lstPanels / m_FocusPanel (Engine_classes.h LE2), UBioSFPanel.nmTag
constexpr size_t SFManager_Panels = 0x00A8;                  // TArray<UBioSFPanel*>
constexpr size_t SFManager_FocusPanel = 0x0108;              // UBioSFPanel*
constexpr size_t SFPanel_Tag = 0x013C;                       // FName nmTag
static_assert(SFManager_Panels == 0x00A8 && SFManager_FocusPanel == 0x0108 && SFPanel_Tag == 0x013C, "BioSFManager/BioSFPanel layout (LE2)");
constexpr size_t PartySelect_MemberInfo = 0x009C;            // TArray<FPartySelectMemberInfo>
constexpr size_t PartySelect_Member1 = 0x010C;               // int m_nPartyMember1
constexpr size_t PartySelect_Member2 = 0x0110;               // int m_nPartyMember2
constexpr size_t PartyMemberInfo_Stride = 0x0058;
constexpr size_t PartyMemberInfo_Tag = 0x0000;               // FName
constexpr size_t PartyMemberInfo_InPartyLabel = 0x0020;      // FName (plot bool)
static_assert(SFHandler_Panel == 0x0080 && PartySelect_MemberInfo == 0x009C && PartySelect_Member1 == 0x010C &&
              PartySelect_Member2 == 0x0110 && PartyMemberInfo_Stride == 0x0058 && PartyMemberInfo_InPartyLabel == 0x0020,
              "SDK LE2 UBioSFHandler_PartySelection");
// v0.19.11 (overnight Track 3 item 6, research probe `react`): ME2 keeps custom actions (hit reactions included:
// SFXCustomAction_DamageReaction and subclasses) on the controller, not the pawn as ME3 does: ASFXAI_NativeBase
// (SFXGame_classes.h LE2) CustomActionClasses / CustomActions / CurrentCustomAction; SFXAI_Core.DoCustomAction(NewAction).
constexpr size_t AINative_CustomActionClasses = 0x0614;      // TArray<UClass*>
constexpr size_t AINative_CustomActions = 0x0624;            // TArray<UBioCustomAction*>
constexpr size_t AINative_CurrentCustomAction = 0x0650;      // byte (0 = none)
static_assert(AINative_CustomActionClasses == 0x0614 && AINative_CustomActions == 0x0624 && AINative_CurrentCustomAction == 0x0650,
              "SDK LE2 ASFXAI_NativeBase custom actions");
constexpr size_t SFXEngine_CurrentSaveGame = 0x0BE0;         // USFXSaveGame*
// v0.19.145 (heavy weapons): FName PlayerLoadoutWeapons[6] (SDK LE2 SFXGame_classes.h USFXEngine 0x0B94); group 5 = Shepard's heavy weapon
constexpr size_t SFXEngine_PlayerLoadoutWeapons = 0x0B94;
// FLoadoutWeaponInfo (SDK LE2 SFXGame_structs.h): ClassName 0x00, UnlockPlotId 0x08 (a plot int name, None = always), Rating 0x10
constexpr size_t LoadoutWeaponInfo_UnlockPlotId = 0x0008;
static_assert(SFXEngine_PlayerLoadoutWeapons == 0x0B94 && LoadoutWeaponInfo_UnlockPlotId == 0x0008, "SDK LE2 USFXEngine / FLoadoutWeaponInfo");
constexpr size_t SaveGame_Filename = 0x03F0;                 // FString
// v0.21.97 (A4 saves, DECISIONS 80a489e5): USFXEngine bCanWriteSaveToStorage (SDK LE2 SFXGame_classes.h 0x0C40 bit 0x1); the save
// menu (SFXSFHandler_Save.QueryFreeSpace, ME2 dump SFXGame.txt #18921) sets it before BioPlayerController.SaveGame(GetNewSaveIdx()).
constexpr size_t SFXEngine_SaveFlags = 0x0C40;
constexpr uint32_t SFXEngine_bCanWriteSaveToStorage = 0x00000001;
static_assert(SFXEngine_SaveFlags == 0x0C40 && SFXEngine_bCanWriteSaveToStorage == 0x1, "SDK LE2 USFXEngine bCanWriteSaveToStorage");
constexpr size_t Conversation_ReplyIndices = 0x0108;         // TArray<int> m_lstCurrentReplyIndices (on UBioConversation)
constexpr size_t Conversation_InterruptInfo = 0x02A0;        // FBioInterruptReplyInfo (flags at +0x0C: bEnabled 1, bActivated 2)
constexpr size_t Conversation_ResRefID = 0x0320;
constexpr size_t BioPC_PlayerSelection = 0x0A80;           // UBioPlayerSelection* m_oPlayerSelection (ABioPlayerController; v0.19.1 R3)
constexpr size_t PlayerSelection_CurrentTarget = 0x0070;   // AActor* m_oCurrentSelectionTarget
// v0.21.288 (E122-1): UBioPlayerSelection's ranges (squared by FindCurrentSelectionTarget, exe+0xac0530) and mode; with the mode at 0
// (BIO_SELECTION_MODE_INACTIVE) UpdateSelection (exe+0xace8f0) returns before it looks for a target, and keeps the one it had
constexpr size_t PlayerSelection_FarRange = 0x0094;        // float SelectionFarRange
constexpr size_t PlayerSelection_CloseRange = 0x009C;      // float SelectionCloseRange
constexpr size_t PlayerSelection_Mode = 0x00A8;            // uint8 m_eCurrentSelectionMode (0 inactive, 1 normal, 2 spectator)
constexpr size_t Conversation_Owner    = 0x02C0;           // AActor* m_pConversationOwner (v0.19.1 R3: who the scene is with)
constexpr size_t Conversation_Player   = 0x02C8;           // AActor* m_pConversationPlayer (v0.21.134: its Controller must be a BioPlayerController)
static_assert(Conversation_Player == Conversation_Owner + 8, "SDK LE2 UBioConversation m_pConversationPlayer");
constexpr size_t Conversation_Speaker  = 0x02D0;           // AActor* m_pSpeaker
constexpr size_t Conversation_PrevSpeaker = 0x02D8;        // AActor* m_oPreviousSpeaker (v0.21.178, LE2 SDK SFXGame_classes.h)
constexpr size_t Conversation_Listener = 0x02E0;           // AActor* m_pListener
constexpr size_t Conversation_SpeakerList = 0x00D8;        // TArray<FBioDialogSpeaker> m_SpeakerList (v0.21.137: probe convinfo, JunCvL 003227)
constexpr size_t DialogSpeaker_Size = 0x10;                 // FBioDialogSpeaker: FName sSpeakerTag +0x00, AActor* aSpeaker +0x08 (transient)
constexpr size_t DialogSpeaker_Actor = 0x08;
constexpr size_t Conversation_ExtraParticipants = 0x01A8; // TArray<ABioPawn*> m_aExtraParticipants
static_assert(Conversation_SpeakerList == 0xD8 && DialogSpeaker_Size == 0x10 && Conversation_ExtraParticipants == 0x1A8, "SDK LE2 BioConversation m_SpeakerList");
// v0.21.308 (E220-1; FBioDialogNode / FBioDialogEntryNode, SFXGame_structs.h LE2, and the native start check, exe+0xa22f60 and +0xa23830)
constexpr size_t Conversation_StartingList = 0x00A8;       // TArray<int> m_StartingList
constexpr size_t Conversation_EntryList = 0x00B8;          // TArray<FBioDialogEntryNode> m_EntryList
constexpr size_t EntryNode_Stride = 0x006C;
constexpr size_t DialogNode_ConditionalFunc = 0x001C, DialogNode_ConditionalParam = 0x0020, DialogNode_Flags = 0x0038;
constexpr uint32_t DialogNode_bFireConditional = 0x00000001;   // with it on, a function of -1 is no condition
static_assert(Conversation_StartingList + 0x10 == Conversation_EntryList && DialogNode_ConditionalParam == DialogNode_ConditionalFunc + 4 && DialogNode_Flags < EntryNode_Stride, "SDK LE2 BioConversation starts");
constexpr size_t Conversation_Stage    = 0x02F0;           // ABioStage* m_stage (transient; v0.21.337)
constexpr size_t BioStage_Placement    = 0x028C;           // TMap<FName, AActor*> ABioStage.m_mapPlacement: seat name -> who sits there; its elements' TArray comes first
constexpr size_t PlacementPair_Size = 0x18, PlacementPair_Actor = 0x08;   // FName, AActor*, hash next, hash index
constexpr size_t SeqAction_Targets     = 0x00DC;           // TArray<UObject*> USequenceAction.Targets (v0.21.337)
constexpr size_t Conversation_CurrentEntry = 0x0324;
constexpr size_t Conversation_SelectedReply = 0x032C;
constexpr size_t Conversation_DelayedReplyChoice = 0x0360;   // int m_nDelayedReplyChoice (UBioConversation; v0.21.318)
constexpr size_t Conversation_CurrentReply = 0x0330;
constexpr size_t Conversation_Flags38C = 0x038C;
constexpr uint32_t Conversation_bConversationEnded = 0x00000004;
constexpr uint32_t Conversation_bAmbient = 0x00000200;     // m_bAmbient (Flags38C, CPF_Transient; v0.19.8 E3.4)
constexpr size_t StartConversation_Conv = 0x0110;          // UBioConversation* Conv (UBioSeqAct_StartConversation)
constexpr size_t StartConversation_Owner = 0x0118;         // AActor* m_oOwner (v0.21.309)
constexpr size_t StartConversation_Flags = 0x0124;         // bitfield: m_bPreLoading 0x40, m_bPlayRequested 0x80
constexpr size_t StartConversation_Stage = 0x0128;         // ABioStage* m_pStage (USFXSeqAct_StartConversation): without it ConversationStart (exe+0xb136c0) gives up
constexpr size_t Conversation_State354 = 0x0354;           // what the native start (exe+0xa2dc00) sets: 0x2000 prepared, 0x1000 waits for the first sound
static_assert(StartConversation_Owner == StartConversation_Conv + 8 && StartConversation_Stage == StartConversation_Flags + 4, "SDK LE2 StartConversation");
static_assert(Conversation_Flags38C == 0x038C && Conversation_bAmbient == 0x200 && StartConversation_Conv == 0x0110, "SDK LE2 BioConversation / StartConversation");
enum SaveGameType : uint8_t { SaveGameType_Manual = 0, SaveGameType_Quick, SaveGameType_Auto, SaveGameType_Chapter, SaveGameType_Legacy };
// --- Stage 1 run 2 probes (v0.16.2; Engine_classes.h / SFXGame_classes.h / Engine_structs.h, LE2) -------------
constexpr size_t WorldInfo_TimeDilation = 0x0758;          // float
constexpr size_t WorldInfo_TimeSeconds = 0x0760;           // float (game time; stops while paused)
constexpr size_t WorldInfo_RealTimeSeconds = 0x0764;       // float
constexpr size_t WorldInfo_GRI = 0x06BC;                   // AGameReplicationInfo* (transient: each world makes its own; v0.19.5 K1)
static_assert(WorldInfo_RealTimeSeconds == 0x0764 && WorldInfo_GRI == 0x06BC, "SDK LE2 AWorldInfo");
constexpr size_t Emitter_Component = 0x028C;             // v0.21.299: AEmitter.ParticleSystemComponent
constexpr size_t Particle_Template = 0x0320;             // UParticleSystemComponent.Template; its flags at 0x354
constexpr size_t Particle_Flags = 0x0354;
constexpr size_t MovieBink_Flags = 0x0128;                // v0.21.298: BioSeqAct_MovieBink: m_bFiredBinkStartEvent 0x1, m_bKeepTryingToPlay 0x2
constexpr size_t Door_Type = 0x03CE;                       // v0.21.296: byte (ASFXDoor.m_DoorType: 0 Manual, 1 Proximity, 2 AutoEntrance, 3 AutoExit)
constexpr size_t Door_CurrentDoorState = 0x03CC;           // byte (ASFXDoor.m_CurrentDoorState: 0 Closed, 1 Open, 2 Hackable, 3 PlotLocked, 4 Disabled)
constexpr size_t PowerManager_Powers = 0x0060;             // TArray<USFXPower*>
constexpr size_t Power_PowerName = 0x00F0;                 // FName (USFXPower)
constexpr size_t Power_Rank = 0x0188;                      // float
// v0.19.118 (census N1, ME3 v0.18.34/35): SFXGame_classes.h LE2 ABioWorldInfo m_WorldStreamingStates 0x840
// (TArray<FWorldStreamingState>: FName Name 0x0, Enabled bit 0 of the dword at 0x8, 0xC each) and ABioTriggerStream
// StreamingStates 0x2CC (TArray<FBioStreamingState>, 0x5C each, FName StateName 0x40); SFXGame_structs.h LE2
constexpr size_t BioWorldInfo_WorldStreamingStates = 0x0840;
constexpr size_t WorldStreamingState_Name  = 0x0000;
constexpr size_t WorldStreamingState_Flags = 0x0008;
constexpr size_t WorldStreamingState_Size  = 0x000C;
constexpr size_t BioTriggerStream_TierInfo = 0x02E4;       // UBioTierInfo* (v0.21.196)
constexpr size_t BioTierInfo_Flags = 0x007C;               // Enabled 0x1, IsFloor 0x2, IsGlobal 0x4 (SDK LE2 UBioTierInfo)
constexpr uint32_t BioTierInfo_Enabled = 0x1, BioTierInfo_IsGlobal = 0x4;
constexpr size_t BioTriggerStream_StreamingStates = 0x02CC;
constexpr size_t BioStreamingState_StateName = 0x0040;
constexpr size_t BioStreamingState_VisibleChunkNames = 0x0010;   // v0.21.75: TArray<FName> (SFXGame_structs.h LE2 FBioStreamingState)
constexpr size_t BioStreamingState_Size      = 0x005C;
static_assert(BioWorldInfo_WorldStreamingStates == 0x840 && BioTriggerStream_StreamingStates == 0x2CC && BioStreamingState_Size == 0x5C,
              "SDK LE2 BioWorldInfo / BioTriggerStream streaming states");
static_assert(BioTriggerStream_TierInfo == 0x2E4 && BioTierInfo_Flags == 0x7C, "SDK LE2 ABioTriggerStream.TierInfo / UBioTierInfo flags");
// v0.19.117 (squad menu power pictures): USFXPower.Ranks (TArray<FRankInfo>, 0x10 each: Icon, Name, Description, UnlockBlurb;
// SFXGame_classes/structs.h LE2); a rank's Icon is a frame of GUI_SF_RecordScreen.RecordScreen's icon sprite
constexpr size_t Power_Ranks = 0x00A0;
constexpr size_t RankInfo_Size = 0x10;
constexpr size_t RankInfo_Icon = 0x00;
// v0.21.13 (B3, the squad menu toward ME3's): the texts the squad screen shows (string refs; SFXGame_classes.h USFXPower 0x168/0x16C,
// SFXGame_structs.h FRankInfo Name 0x4 / Description 0x8)
constexpr size_t RankInfo_Name = 0x04;
constexpr size_t RankInfo_Description = 0x08;
constexpr size_t Power_DisplayName = 0x0168;                // int (string ref)
constexpr size_t Power_Description = 0x016C;                // int (string ref)
static_assert(RankInfo_Name == 0x4 && RankInfo_Description == 0x8 && Power_DisplayName == 0x168 && Power_Description == 0x16C,
              "SDK LE2 USFXPower DisplayName/Description, FRankInfo");
// v0.19.0 rank probe: SFXPowerLevelUpHelper (the squad screen's rank API; RESEARCH_LE2 "Lead for squad ranks")
constexpr size_t LevelUpHelper_Powers = 0x0060;            // TArray<USFXPower*>
constexpr size_t LevelUpHelper_Pawn   = 0x0088;            // ABioPawn*
constexpr size_t LevelUpHelper_PointsSpent = 0x0090;       // int
constexpr size_t BioPawn_PawnType = 0x082C;                // UBioPawnType*, transient: Actor.Spawn's pActorType (v0.19.1; a spawn without it crashed ME2, RUNT 000108)
constexpr size_t BioPawn_TalentPoints = 0x0960;            // int, transient (ABioPawn): unspent squad/Shepard points
// v0.21.15 (probe grantxp, B315-2; SFXGame_classes.h LE2): ABioPawn.CharacterLevel, ASFXPawn_Player.TotalXP
constexpr size_t BioPawn_CharacterLevel = 0x0920;          // int, transient (ABioPawn)
constexpr size_t PawnPlayer_TotalXP = 0x0DAC;              // float, transient (ASFXPawn_Player)
static_assert(BioPawn_CharacterLevel < BioPawn_TalentPoints, "SDK LE2 ABioPawn: CharacterLevel 0x920 before TalentPoints 0x960");
constexpr size_t Power_EvolvedPowerClass1 = 0x00E0;        // UClass* (USFXPower): the two rank-4 evolutions
constexpr size_t Power_EvolvedPowerClass2 = 0x00E8;
constexpr size_t Power_TimeUntilNextUse = 0x0198;          // float
// v0.19.16 (Track 3 item 5, fake casts; SFXGame_classes.h LE2): SFXPower wraps the old BioPower, whose transient flags are
// what the native BioSeqAct_FakeUsePowerOn uses (bDisableAnimation / bDisableVFX / bDisableDamageAndEffects on the action).
constexpr size_t Power_OldPower = 0x0160;                  // UBioPower* (USFXPower), transient
constexpr size_t Power_CapabilityType = 0x01A9;            // v0.21.237: byte EBioCapabilityTypes (USFXPower, SFXGame_classes.h LE2)
constexpr uint8_t BioCaps_Death = 9;
constexpr uint32_t PawnBehavior_bCanUseDeathCapabilities = 0x00010000;   // v0.21.237: in PawnBehavior_Flags33C (UBioPawnBehavior)
static_assert(Power_CapabilityType == 0x1A9 && Power_CapabilityType > Power_TimeUntilNextUse && PawnBehavior_Flags33C == 0x33C, "SFXPower.CapabilityType, BioPawnBehavior flags (LE2)");
constexpr size_t PowerManager_SharedCooldownRemaining = 0x0090;   // float (USFXPowerManager), transient
constexpr size_t BioPower_Script = 0x0088;                 // UBioPowerScript* (UBioPower)
constexpr size_t BioPower_CooldownRemaining = 0x00A4;      // float m_fCooldownRemaining
constexpr size_t BioPower_Flags = 0x00AC;                  // m_bFakePower 0x1, m_bDisableVFX 0x2, m_bDisableDamageAndEffects 0x4, m_bDisableAnimation 0x8
constexpr uint32_t BioPower_bFakePower = 0x1;
constexpr uint32_t BioPower_bDisableDamageAndEffects = 0x4;
constexpr size_t PowerScript_LocationToAimAt = 0x00A0;     // FVector m_vLocationToAimAt (UBioPowerScript), transient
constexpr size_t PowerScript_TargetToAimAt = 0x00B4;       // AActor* m_oTargetToAimAt, transient (unaligned in the SDK too)
static_assert(Power_OldPower == 0x160 && BioPower_Script == 0x88 && BioPower_Flags == 0xAC && PowerScript_TargetToAimAt == 0xB4 &&
              PowerManager_SharedCooldownRemaining == 0x90, "SDK LE2 SFXPower / BioPower / BioPowerScript");
constexpr size_t GlobalVars_BoolVariables = 0x0060;        // TArray<int> bit array (UBioGlobalVariableTable; plain arrays in LE2)
constexpr size_t GameModeBase_Bindings = 0x00A8;           // TArray<FKeyBind> (USFXGameModeBase)
constexpr size_t KeyBind_Name = 0x0010;                    // FName (FKeyBind: Command FString 0, Name 0x10, flags 0x18; size 0x1C)
constexpr size_t KeyBind_PackedStride = 0x001C;            // LE3's arrays are 0x1C apart; the probe checks
constexpr size_t KeyBind_Flags = 0x0018;                   // v0.19.140: FKeyBind bits Control 0x1, Shift 0x2, Alt 0x4 (SDK LE2 Engine_structs.h)
constexpr uint32_t KeyBind_bControl = 0x1, KeyBind_bShift = 0x2, KeyBind_bAlt = 0x4;
static_assert(KeyBind_Flags + 4 == KeyBind_PackedStride, "FKeyBind (LE2)");
constexpr size_t ActorFactory_SpawnPoints = 0x010C;        // TArray<AActor*> (USeqAct_ActorFactory, base of SFXSeqAct_AIFactory)
constexpr size_t ActorFactory_Factory = 0x0150;            // UActorFactory* (USeqAct_ActorFactory; SDK LE2 Engine_classes.h)
constexpr size_t BioActorFactory_ActorType = 0x00A8;       // UBioActorType* (UBioActorFactory; SDK LE2 SFXGame_classes.h), a pawn's PawnType
constexpr size_t ActorFactory_SpawnCount = 0x0158;         // int
static_assert(ActorFactory_Factory + 8 == ActorFactory_SpawnCount && BioActorFactory_ActorType == 0x00A8, "SeqAct_ActorFactory.Factory (LE2)");
constexpr size_t ActorFactory_SpawnedCount = 0x0164;       // int
// v0.21.114 (n18, me2-qa 002794): USeqAct_ActorFactory flags at 0x16C (bEnabled 0x1, bIsSpawning 0x2, bCheckSpawnCollision 0x4) and
// USFXSeqAct_AIFactory flags at 0x18C (bTestSpawnVisibility 0x4, bAbortOnFailSpawn 0x8); SDK LE2 Engine_classes.h / SFXGame_classes.h
constexpr size_t ActorFactory_Flags16C = 0x016C;
constexpr uint32_t ActorFactory_bIsSpawning = 0x2, ActorFactory_bCheckSpawnCollision = 0x4;
constexpr size_t AIFactory_Flags18C = 0x018C;
constexpr uint32_t AIFactory_bTestSpawnVisibility = 0x4, AIFactory_bAbortOnFailSpawn = 0x8;
static_assert(ActorFactory_SpawnedCount + 8 == ActorFactory_Flags16C && AIFactory_Flags18C == 0x18C, "SeqAct_ActorFactory / SFXSeqAct_AIFactory flags (LE2)");
// --- Stage 1 run 4 probes (v0.16.8; Engine_classes.h / SFXGame_classes.h / SFXGame_structs.h, LE2) ---------------
constexpr size_t SeqObj_ParentSequence = 0x0070;           // USequence* (USequenceObject)
// v0.19.88 (000800: a host movie ForceActivateInput'd on a client never ran): USequence's op lists (LE2 SDK Engine_classes.h)
constexpr size_t Sequence_SequenceObjects    = 0x00DC;     // TArray<USequenceObject*>
constexpr size_t Sequence_ActiveSequenceOps   = 0x00EC;     // TArray<USequenceOp*>
constexpr size_t Sequence_DelayedActivatedOps = 0x011C;     // TArray<FActivateOp>
constexpr size_t Sequence_QueuedActivations   = 0x012C;     // TArray<FQueuedActivationInfo> (Sequence_Flags/bEnabled: below)
// v0.19.126 (O1, the native read of 8 Nov: the Sequence UpdateOp at RVA 0x74f230 ticks its NestedSequences except those also in
// m_aBioPreTickedSequences): USequence NestedSequences 0xFC, m_aBioPreTickedSequences 0x15C (LE2 SDK Engine_classes.h)
constexpr size_t Sequence_NestedSequences = 0x00FC;        // TArray<USequence*>
constexpr size_t Sequence_BioPreTicked    = 0x015C;        // TArray<USequence*>
static_assert(Sequence_NestedSequences == 0xFC && Sequence_BioPreTicked == 0x15C, "USequence nested lists (LE2)");
// v0.19.129 (O1): USequenceOp::UpdateOp(FLOAT DeltaTime) is vtable slot 127 (the 8 Nov image: SeqAct_Latent / MovieBink / Sequence all
// override slot 127; USequence's, RVA 0x74f230, runs its ExecuteActiveOps while it and its parents are enabled)
constexpr int SeqOp_VtUpdateOp = 127;
static_assert(Sequence_ActiveSequenceOps == Sequence_SequenceObjects + 0x10 && Sequence_DelayedActivatedOps == Sequence_ActiveSequenceOps + 0x30 && Sequence_QueuedActivations == Sequence_DelayedActivatedOps + 0x10,
              "USequence op lists (LE2)");
// v0.19.0 story borrowing (ME3's SquadStoryBorrow): what the story is doing with an actor
constexpr size_t Actor_LatentActions   = 0x0100;           // TArray<USeqAct_Latent*> (AActor)
constexpr size_t Interp_GroupInst      = 0x011C;           // TArray<UInterpGroupInst*> (USeqAct_Interp)
constexpr size_t Interp_Flags          = 0x0170;
constexpr uint32_t Interp_bIsPlaying   = 0x00000001;
constexpr uint32_t Interp_bPaused      = 0x00000002;
constexpr uint32_t Interp_bLooping     = 0x00000020;
constexpr size_t InterpGroupInst_Group = 0x0070;           // UInterpGroup*
constexpr size_t InterpGroupInst_GroupActor = 0x0078;      // AActor*
constexpr size_t InterpGroup_GroupName = 0x0078;           // FName (LE1 0x88)
constexpr size_t SeqEvent_Originator   = 0x00FC;           // AActor* (USequenceEvent)
constexpr size_t SeqEvent_Instigator   = 0x0104;           // AActor*
constexpr size_t SeqEvent_TriggerCount = 0x0110;           // int
constexpr size_t SeqEvent_Flags        = 0x0120;
constexpr uint32_t SeqEvent_bEnabled   = 0x00000001;
constexpr size_t Behavior_Flags14C     = 0x014C;           // UBioActorBehavior
constexpr uint32_t Behavior_bMin1HealthOverride = 0x00000008;
constexpr uint32_t Behavior_bMin1Health         = 0x00000010;
// v0.21.248 (004144): BioActorBehavior.IsPlotProtected (native, exe+0x9af1f0): with the override set the first bit, else the actor type's. The game's
// ModifyDamage makes every hit on such a pawn 0
constexpr uint32_t Behavior_bPlotProtected         = 0x01000000;
constexpr uint32_t Behavior_bPlotProtectedOverride = 0x02000000;
constexpr size_t SFXEngine_HenchmanRecords = 0x0AF4;       // TArray<FHenchmanSaveRecord> (USFXEngine)
constexpr size_t SaveGame_HenchmanRecords  = 0x0480;       // TArray<FHenchmanSaveRecord> (USFXSaveGame)
constexpr size_t HenchRecord_Powers        = 0x0000;       // TArray<FPowerSaveRecord> (FHenchmanSaveRecord, SDK size 0xDE)
constexpr size_t HenchRecord_LoadoutWeapons = 0x0050;      // FName[6]
constexpr size_t HenchRecord_Tag           = 0x0080;       // FName
constexpr size_t HenchRecord_CharacterLevel = 0x0090;      // int
constexpr size_t HenchRecord_TalentPoints  = 0x0094;       // int
constexpr size_t PowerRecord_PowerName     = 0x0000;       // FName (FPowerSaveRecord, SDK SFXGame_structs.h LE2; v0.21.16)
constexpr size_t PowerRecord_CurrentRank   = 0x0010;       // float
constexpr size_t PowerRecord_Size          = 0x0018;       // PowerName, PowerClassName, CurrentRank, WheelDisplayIndex
constexpr size_t HenchRecord_Stride        = 0x00E0;       // 0xDE rounded to 8 (TArray members); the probe checks
// v0.19.72 (the squad menu's Gear): USFXPlayerSquadLoadoutData's config lists (SDK LE2 SFXGame_classes.h): AssaultRifles 0xE0,
// Shotguns 0xF0, SniperRifles 0x100, AutoPistols 0x110, HeavyPistols 0x120, HeavyWeapons 0x130 = group g at 0xE0 + 0x10 g, each a
// TArray<FLoadoutWeaponInfo> (0x18: ClassName 0x00, UnlockPlotId 0x08, Rating 0x10, bNotRegularWeaponGUI 0x14).
constexpr size_t SquadLoadout_Groups = 0x00E0, SquadLoadout_GroupStride = 0x10;
constexpr size_t LoadoutWeaponInfo_Stride = 0x18, LoadoutWeaponInfo_ClassName = 0x00;
static_assert(SquadLoadout_Groups + 5 * SquadLoadout_GroupStride == 0x130 && LoadoutWeaponInfo_Stride == 0x18, "SFXPlayerSquadLoadoutData lists (LE2)");
// --- v0.19.0 co-op loop (src/Game/Port; Engine_classes.h / Engine_structs.h / SFXGame_classes.h, LE2) ----------------
constexpr size_t Actor_Acceleration = 0x0154;              // FVector (AActor)
constexpr size_t Actor_GeneratedEvents = 0x00F0;           // TArray<USequenceEvent*>
constexpr size_t Actor_Flags278     = 0x0278;
constexpr uint32_t Actor_bDeleteMe   = 0x00000008;      // v0.19.181: AActor.bDeleteMe (Actor_Flags278, Engine_classes.h LE2): set by Destroy, before GC
constexpr uint32_t Actor_bTearOff    = 0x04000000;      // v0.19.170: AActor.bTearOff (Actor_Flags278, Engine_classes.h LE2): BioPawn.PlayDying sets it
constexpr uint32_t Actor_bHidden    = 0x00000002;
constexpr size_t Actor_Flags27C     = 0x027C;
constexpr uint32_t Actor_bCollideActors = 0x10000000;
constexpr uint32_t Actor_bBlockActors   = 0x80000000;
constexpr uint32_t Actor_bCollideWorld  = 0x20000000;   // v0.19.67: AActor.bCollideWorld (0x27C, Engine_classes.h LE2)
constexpr uint32_t Actor_bCollideWhenPlacing = 0x08000000;   // v0.21.74: AActor.bCollideWhenPlacing (0x27C, Engine_classes.h LE2)
constexpr size_t Actor_Flags280     = 0x0280;
constexpr uint32_t Actor_bJustTeleported = 0x00000400;
constexpr size_t Actor_Physics      = 0x0284;              // byte EPhysics
constexpr uint8_t Physics_Walking   = 1;
constexpr uint8_t Physics_RigidBody = 10;
constexpr uint8_t Physics_None      = 0;                 // v0.19.67 (ME3 v0.18.21 S1 back-port): Engine_classes.h LE2 EPhysics
constexpr uint8_t Physics_Interpolating = 7;
static_assert(Physics_Walking == 1 && Physics_Interpolating == 7 && Physics_RigidBody == 10, "EPhysics (LE2)");
constexpr size_t Pawn_FlashLocation = 0x03B4;              // FVector (APawn)
constexpr size_t Pawn_ShotCount     = 0x05CC;              // int
constexpr size_t Pawn_Flags5DC      = 0x05DC;
constexpr uint32_t Pawn_bIsWalking  = 0x00000004;
constexpr size_t Pawn_Flags5E0      = 0x05E0;
constexpr uint32_t Pawn_bCanPickupInventory = 0x00000010;
constexpr uint32_t Pawn_bNoWeaponFiring     = 0x00004000;
constexpr uint32_t Pawn_bLockDesiredRotation = 0x08000000;  // v0.21.326, in Pawn_Flags5E0 too (SDK LE2 APawn, Engine_classes.h:20521)
constexpr uint32_t Pawn_bDesiredRotationSet = 0x04000000;   // v0.19.102 (P101-1: a walking pawn sets it while it moves)
constexpr size_t Pawn_DesiredRotation = 0x03A8;           // FRotator (APawn, LE2 SDK Engine_classes.h)
constexpr size_t BioPawn_fMoveMag   = 0x0950;              // float (ABioPawn, transient)
constexpr size_t PawnBehavior_AnimMoveSpeedSnapshot = 0x0288;   // float (UBioPawnBehavior.m_fAnimMoveSpeedSnapshot)
// v0.19.98 (P97-1, 000847: the host's copy of a played squadmate moved at 400 u/s while its locomotion read Idle; ME1's
// v0.20.48 found m_fDesiredMaxSpeed 0 holds the speed blend at 0): LE2 SDK SFXGame_classes.h UBioPawnBehavior
constexpr size_t PawnBehavior_DesiredMaxSpeed = 0x02C8;          // float, transient
static_assert(PawnBehavior_DesiredMaxSpeed > PawnBehavior_AnimMoveSpeedSnapshot, "UBioPawnBehavior speed fields (LE2)");
constexpr size_t BioPC_KismetNoSaveReason = 0x0B14;        // int (ABioPlayerController)
constexpr size_t BioPC_FlagsB7C     = 0x0B7C;
constexpr uint32_t BioPC_bKismetNoSave = 0x00002000;
constexpr size_t GlobalVars_IntVariables = 0x0070;         // TArray<int> (UBioGlobalVariableTable, plain arrays in LE2)
constexpr size_t GlobalVars_FloatVariables = 0x0080;       // TArray<float>
constexpr size_t SeqOp_OutputLinks     = 0x0098;           // TArray<FSeqOpOutputLink> (USequenceOp)
constexpr size_t SeqOp_ActivateCount   = 0x00CC;           // int, transient
constexpr size_t Gate_Flags            = 0x0100;           // v0.21.250: USeqAct_Gate.bOpen 0x1 (AutoCloseCount 0xF8, CurrentCloseCount 0xFC; open by default)
constexpr uint32_t Gate_bOpen          = 0x00000001;
constexpr int Gate_InputClose          = 2;                // its inputs: In, Open, Close, Toggle
// v0.19.1 PortScenes (ME3's CutsceneWatch scene ops, WORKLIST_2026-10-20 R1): op inputs and variables, matinee data
constexpr size_t SeqOp_InputLinks      = 0x0088;           // TArray<FSeqOpInputLink> (USequenceOp)
constexpr size_t SeqOp_VariableLinks   = 0x00A8;           // TArray<FSeqVarLink>
constexpr size_t SeqInputLink_Stride   = 0x002C;           // FSeqOpInputLink (LE3 0x28)
constexpr size_t SeqInputLink_Flags    = 0x0028;           // bHasImpulse 1, bDisabled 2
constexpr uint32_t SeqInputLink_bHasImpulse = 0x00000001;
constexpr uint32_t SeqInputLink_bDisabled = 0x00000002;     // v0.21.99 (F2697): SDK LE2 Engine_structs.h FSeqOpInputLink bit 0x2
static_assert(SeqInputLink_Flags + 4 == SeqInputLink_Stride, "the flags word ends FSeqOpInputLink (LE2)");
constexpr size_t SeqVarLink_Stride     = 0x004C;           // FSeqVarLink
constexpr size_t SeqVarLink_LinkedVariables = 0x0000;      // TArray<USequenceVariable*>
constexpr size_t SeqVarLink_LinkDesc   = 0x0010;           // FString
constexpr size_t SeqVarObject_ObjValue = 0x00AC;           // UObject* (USeqVar_Object)
constexpr size_t GetNearestObject_Flags = 0x00F8;          // UBioSeqAct_GetNearestObject (SDK LE2): bGetFurthest 0x1
constexpr size_t Interp_InterpData     = 0x0144;           // UInterpData* (USeqAct_Interp)
constexpr size_t Interp_Position       = 0x0158;           // float
constexpr size_t Interp_PlayRate       = 0x0154;           // float (v0.21.202: probe hammer chase; Engine_classes.h USeqAct_Interp)
constexpr size_t AttachToActor_Flags  = 0x0118;           // v0.21.229: bDetach 0x1 (USeqAct_AttachToActor, Engine_classes.h LE2)
constexpr uint32_t AttachToActor_bDetach = 0x1u;
constexpr size_t Interp_Flags170       = 0x0170;           // bIsPlaying 0x1, bPaused 0x2
constexpr size_t SeqVarFloat_FloatValue = 0x0090;          // float (USeqVar_Float)
static_assert(Interp_PlayRate + 4 == Interp_Position && Interp_Flags170 == Interp_Position + 0x18, "USeqAct_Interp (LE2)");
constexpr size_t InterpData_InterpLength = 0x00B8;         // float (UInterpData, Engine_classes.h LE2; v0.21.260, S1)
constexpr size_t InterpData_InterpGroups = 0x0090;         // TArray<UInterpGroup*> (UInterpData)
static_assert(InterpData_InterpLength == InterpData_InterpGroups + 0x28, "UInterpData (LE2)");
constexpr size_t Actor_Base            = 0x01A0;           // AActor*
// v0.19.116 (probe pets): AActor.Owner / Instigator (Engine_classes.h LE2)
constexpr size_t Actor_OwnerField      = 0x0198;
constexpr size_t Actor_InstigatorField = 0x01A8;
static_assert(Actor_OwnerField + 0x08 == Actor_Base && Actor_InstigatorField == Actor_Base + 0x08, "AActor.Owner/Instigator (LE2)");
constexpr size_t SeqOutputLink_Stride  = 0x0038;           // FSeqOpOutputLink (LE3 0x34)
constexpr size_t SeqOutputLink_Links   = 0x0000;           // TArray<FSeqOpOutputInputLink>
constexpr size_t SeqOutputLink_Flags   = 0x0034;
constexpr uint32_t SeqOutputLink_bHasImpulse = 0x00000001;
constexpr size_t SeqOutputInputLink_Stride = 0x000C;       // FSeqOpOutputInputLink { USequenceOp* LinkedOp; int InputLinkIdx; }
constexpr size_t SeqOutputInputLink_LinkedOp = 0x0000;
constexpr size_t SeqOutputInputLink_InputLinkIdx = 0x0008;
constexpr size_t SeqEvent_ActivationTime = 0x010C;         // float (USequenceEvent)
constexpr size_t SeqEvent_MaxTriggerCount = 0x0114;        // int
constexpr size_t SeqEvent_ReTriggerDelay = 0x0118;         // float
constexpr size_t SeqEvent_WhoTriggers  = 0x0125;           // byte
constexpr size_t SeqEventUsed_InteractDistance = 0x0160;   // float (USeqEvent_Used)
constexpr size_t SeqEventUsed_Flags    = 0x0164;
constexpr size_t SeqEventTouch_Flags   = 0x0158;          // bForceOverlapping 0x1, bUseInstigator 0x2, m_bIgnoreVehicleTransitions 0x4, bAllowDeadPawns 0x8
constexpr uint32_t SeqEventTouch_bForceOverlapping = 0x00000001;
static_assert(SeqEventTouch_Flags == 0x0148 + 0x10, "USeqEvent_Touch (LE2): after TouchedList");
constexpr uint32_t SeqEventUsed_bAimToInteract = 0x00000001;
constexpr size_t Sequence_Flags        = 0x0190;           // USequence
constexpr uint32_t Sequence_bEnabled   = 0x00000002;
// v0.19.15 (P7-5: hub uses sorted as story at a sub-sequence or a remote event): following a chain into a
// sub-sequence (its input links lead to the SeqEvent_SequenceActivated inside) and to remote events (LE2 SDK)
constexpr size_t SeqInputLink_LinkedOp = 0x0018;           // USequenceOp* (FSeqOpInputLink)
constexpr size_t SeqActRemote_EventName = 0x0110;          // FName (USeqAct_ActivateRemoteEvent)
constexpr size_t SeqEvtRemote_EventName = 0x0138;          // FName (USeqEvent_RemoteEvent)
constexpr size_t SeqEventTouch_TouchedList = 0x0148;     // v0.21.162: TArray<AActor*> TouchedList (USeqEvent_Touch, Engine_classes.h LE2)
static_assert(SeqEventTouch_TouchedList == 0x148, "SDK LE2 SeqEvent_Touch.TouchedList");
static_assert(SeqInputLink_LinkedOp + 0x10 == SeqInputLink_Flags, "LinkedOp, QueuedActivations, ActivateDelay, flags (LE2)");
static_assert(SeqEvent_TriggerCount == 0x0110 && SeqEvent_Originator == 0x00FC, "SequenceEvent fields (LE2)");
// The names the shared port modules use (each port game defines them).
constexpr size_t Actor_HiddenFlags  = Actor_Flags278;
constexpr uint32_t Actor_bTickIsDisabled = 0x00000040;  // v0.21.227: in Actor_Flags278 (Engine_classes.h LE2 AActor)
constexpr uint32_t Actor_bNoTick    = 0x02000000;       // v0.21.227: in Actor_Flags280 (Engine_classes.h LE2 AActor)
static_assert(Actor_Flags280 == Actor_Flags278 + 8, "LE2 actor flags");
constexpr size_t Actor_CollideFlags = Actor_Flags27C;
constexpr size_t Pawn_PickupFlags   = Pawn_Flags5E0;

// v0.19.25 (docs/LE2/WORKLIST_2026-10-31 item 7, me2-qa's 000481): the game's power wheel (SDK LE2 SFXGame_classes.h /
// SFXGame_structs.h). MassEffectGuiManager.m_oSFPowerWheelHandler; SFXSFHandler_PowerWheel's pawns (the native
// SetupPlayerPowers fills them and m_aPowerIcons; Shepard's row is m_pShepardPawn) and its icons (SFXPowerWheelIconPower:
// last member eDesiredState at 0x91; size 0x92, 4-byte packed like FMemberData (0x3C) -> 0x94 apart: v0.19.26, 000489 read
// garbage from the second icon on with 0x98).
constexpr size_t GuiManager_PowerWheelHandler = 0x0144;
// v0.21.2 (people session 13 Nov, Player 2's 21:39:40 crash at +0xbe3e7a): MassEffectGuiManager.Player (APlayerController*,
// SFXGame_classes.h 0x01BC). The wheel handler's native tick takes m_pPlayerController from it when its own is None (after
// OnPanelRemoved's CleanupReferences) and reads its GameModeManager2 without a check; BioPlayerController.Destroyed sets it
// to None (SFXGame.txt #13501), RegisterOnlineDelegates to Self (only at the PC's start).
constexpr size_t GuiManager_Player            = 0x01BC;
// v0.21.78 (WheelLE2): MassEffectGuiManager.m_oConversationHandler and UBioSFHandler_Conversation's flag word (SFXGame_classes.h LE2)
constexpr size_t GuiManager_ConversationHandler = 0x016C;
constexpr size_t ConvHandler_Flags = 0x012C;
constexpr uint32_t ConvHandler_bInvestigateSubMenu = 0x00000001;   // m_bDisplayInvestigateSubMenu
constexpr uint32_t ConvHandler_bDisplayingWheel = 0x00000002;      // m_bDisplayingWheel
static_assert(GuiManager_ConversationHandler == 0x016C && ConvHandler_Flags == 0x012C, "SDK LE2 m_oConversationHandler / BioSFHandler_Conversation");
static_assert(GuiManager_Player % 4 == 0 && GuiManager_Player > GuiManager_PowerWheelHandler, "MassEffectGuiManager.Player (LE2)");
// v0.21.84 (HudWatchLE2): the mission HUD (SDK LE2 SFXGame_classes.h, UMassEffectGuiManager / USFXSFHandler_HUD)
constexpr size_t GuiManager_SFHudHandler      = 0x0134;   // USFXSFHandler_HUD* m_oSFHudHandler
constexpr size_t HudHandler_PlayerController  = 0x04C8;   // ABioPlayerController* m_pPlayerController
constexpr size_t HudHandler_Flags             = 0x057C;   // m_bInteractive 0x1, m_bInRange 0x2, m_bTargetStatusVisible 0x4, then:
constexpr uint32_t HudHandler_bInSquadCommandMode = 0x8;
constexpr uint32_t HudHandler_bWeaponVisible      = 0x10;
static_assert(GuiManager_SFHudHandler + 0x10 == GuiManager_PowerWheelHandler && HudHandler_PlayerController < HudHandler_Flags, "SDK LE2 m_oSFHudHandler / SFXSFHandler_HUD");
constexpr size_t PowerWheel_PowerIcons        = 0x0234;  // TArray<SFXPowerWheelIconPower>
constexpr size_t PowerWheel_PlayerController  = 0x0420;
constexpr size_t PowerWheel_PlayerSquad       = 0x0428;
constexpr size_t PowerWheel_ShepardPawn       = 0x0438;
constexpr size_t PowerWheel_Hench1Pawn        = 0x0440;
constexpr size_t PowerWheel_Hench2Pawn        = 0x0448;
constexpr size_t PowerWheel_ProcessedSquadPop = 0x0470;  // int m_nProcessedSquadPopulation
constexpr size_t PowerWheel_Mode              = 0x051C;  // byte m_ePowerWheelMode
constexpr size_t PowerWheelIcon_Size   = 0x94;
constexpr size_t PowerWheelIcon_Power  = 0x68;           // SFXPower* pPower
constexpr size_t PowerWheelIcon_Pawn   = 0x70;           // BioPawn* pPawn
constexpr size_t PowerWheelIcon_Name   = 0x78;           // FName nmPowerName
constexpr size_t PowerWheelIcon_ID     = 0x88;           // int nPowerID
constexpr size_t PowerWheelIcon_Flags  = 0x8C;           // bSelected 0x1, bVisible 0x2, bMapped 0x8, bQuickSlotIcon 0x20
constexpr size_t PowerWheelIcon_State  = 0x90;           // byte eState
static_assert(PowerWheelIcon_Size >= PowerWheelIcon_State + 2 && PowerWheelIcon_Size % 4 == 0, "SFXPowerWheelIconPower (LE2)");
constexpr size_t BioPlayerSquad_PlayerPawn = 0x03BC;  // BioPawn* m_playerPawn (v0.19.26: logged with the wheel)
constexpr size_t BioPlayerSquad_InitialPlayerPawn = 0x03C4;  // BioPawn* m_InitialPlayerPawn (v0.19.28)

#pragma pack(push, 4)

struct FNameRaw { uint32_t Index; int32_t Number; };       // Offset:29 | Chunk:3, Number (same in all three games)
struct FVectorRaw { float X, Y, Z; };
struct FRotatorRaw { int32_t Pitch, Yaw, Roll; };
struct FStringRaw { wchar_t* Data; int32_t Count; int32_t Max; };
struct TArrayRaw { void* Data; int32_t Count; int32_t Max; };

namespace Parms {
struct GetMapName { uint32_t bIncludePrefix; FStringRaw ReturnValue; };            // AWorldInfo_execGetMapName_Parms
static_assert(offsetof(GetMapName, ReturnValue) == 0x04, "GetMapName layout");
struct ConsoleCommand { FStringRaw Command; uint32_t bWriteToLog; FStringRaw ReturnValue; };   // APlayerController_execConsoleCommand_Parms
static_assert(offsetof(ConsoleCommand, ReturnValue) == 0x14, "ConsoleCommand layout");
struct BoolParm { uint32_t bValue; };                                               // IgnoreMoveInput / IgnoreLookInput
struct GetViewTarget { void* ReturnValue; };
// APlayerController_execSetViewTarget_Parms: NewViewTarget, then FViewTargetTransitionParams (0x0C in LE2:
// BlendTime, BlendExp, BlendFunction; LE3's has bSkipCameraReset too and is 0x10).
struct SetViewTarget { void* NewViewTarget; float BlendTime; float BlendExp; uint8_t BlendFunction; uint8_t pad[3]; };
static_assert(sizeof(SetViewTarget) == 0x14, "SetViewTarget layout (LE2)");
struct Possess { void* aPawn; uint32_t bVehicleTransition; };                       // A(Player)Controller_eventPossess_Parms
static_assert(offsetof(Possess, bVehicleTransition) == 0x08, "Possess layout");
struct SetCurrentWeapon { void* DesiredWeapon; };                                   // AInventoryManager_execSetCurrentWeapon_Parms
// v0.16.1 Stage 1 probes
struct SetRBPosition { FVectorRaw NewPos; FNameRaw BoneName; };                      // v0.21.6: UPrimitiveComponent_execSetRBPosition_Parms (0x14)
struct SetRBLinearVelocity { FVectorRaw NewVel; uint32_t bAddToCurrent; };          // v0.21.6: UPrimitiveComponent_execSetRBLinearVelocity_Parms
struct SetLocation { FVectorRaw NewLocation; uint32_t ReturnValue; };              // AActor_execSetLocation_Parms (no bDebugFailure in LE2)
static_assert(offsetof(SetLocation, ReturnValue) == 0x0C, "SetLocation layout (LE2)");
struct EnableAI { uint32_t bEnable; int32_t nRequestedBy; uint32_t ReturnValue; };   // ASFXAI_NativeBase_eventEnableAI_Parms
static_assert(offsetof(EnableAI, ReturnValue) == 0x08, "EnableAI layout");
// USFXPowerLevelUpHelper_exec*_Parms (script functions; the SDK's locals follow and aren't ours to pass)
struct LevelUpInit { void* WorldInfo; uint32_t ReturnValue; };                       // Initialize
static_assert(offsetof(LevelUpInit, ReturnValue) == 0x08, "SFXPowerLevelUpHelper.Initialize layout (LE2)");
struct LevelUpSetPawn { void* Pawn; uint32_t ReturnValue; };                         // SetPawn
static_assert(offsetof(LevelUpSetPawn, ReturnValue) == 0x08, "SFXPowerLevelUpHelper.SetPawn layout (LE2)");
struct LevelUpPoints { int32_t ReturnValue; };                                       // GetRemainingPoints
struct AddTalentPoints { int32_t nPoints; };
struct SavePowers { void* Pawn; TArrayRaw Records; };                              // USFXSaveGame_execSavePowers_Parms (out array<PowerSaveRecord>; v0.21.15)
static_assert(sizeof(SavePowers) == 0x18, "SDK LE2 SavePowers parms: Pawn 0x0, Records 0x8");
struct EnsureHenchRecord { void* Hench; };
using LoadPowers = SavePowers;                                                     // USFXSaveGame_execLoadPowers_Parms: Pawn 0x0, out Records 0x8 (v0.21.17)                                         // USFXSaveGame_execEnsureHenchmanRecordExists_Parms
struct GrantXP { float XP; uint32_t bSkipNotify; };                                // ABioPlayerController_execGrantXP_Parms (v0.21.15)
static_assert(sizeof(GrantXP) == 8, "SDK LE2 GrantXP parms: XP 0x0, bSkipNotify 0x4");
struct MedigelGet { int32_t ReturnValue; };                                        // UBioPawnBehavior_eventGetMediGel_Parms (v0.19.1 R5)
struct MedigelAdjust { int32_t nAmt; };                                            // UBioPawnBehavior_eventAdjustMediGel_Parms                                         // ABioPawn_execAddTalentPoints_Parms
struct LevelUpEvolve { void* OriginalPower; void* EvolvedPowerClass; };              // EvolvePower
static_assert(offsetof(LevelUpEvolve, EvolvedPowerClass) == 0x08, "SFXPowerLevelUpHelper.EvolvePower layout (LE2)");
struct LevelUpCanIncrease { int32_t nPowerIndex; int32_t nCostToIncrease; uint32_t ReturnValue; };
static_assert(offsetof(LevelUpCanIncrease, ReturnValue) == 0x08, "SFXPowerLevelUpHelper.CanIncreaseRank layout (LE2)");
struct LevelUpIndexBool { int32_t nPowerIndex; uint32_t ReturnValue; };              // IncreaseRank, IsUnlocked
struct LevelUpIndexInt { int32_t nPowerIndex; int32_t ReturnValue; };                // GetAvailableRank
struct LevelUpIndexFloat { int32_t nPowerIndex; float ReturnValue; };                // GetCurrentRank
static_assert(offsetof(LevelUpIndexFloat, ReturnValue) == 0x04, "SFXPowerLevelUpHelper.GetCurrentRank layout (LE2)");
struct FloatReturn { float ReturnValue; };                                          // BioPawn.GetCurrentHealth/GetCurrentShields/GetMaxHealth
struct NameReturn { FNameRaw ReturnValue; };                                        // Object.GetStateName
struct IsTimerActive { FNameRaw inTimerFunc; void* inObj; uint32_t ReturnValue; uint8_t pad[0x2C]; };   // v0.21.201: AActor_execIsTimerActive_Parms
static_assert(offsetof(IsTimerActive, inObj) == 0x8 && offsetof(IsTimerActive, ReturnValue) == 0x10, "IsTimerActive layout (LE2)");
// ABioPlayerController_execSquadOrderUsePower_Parms (native, no return): name, pawn, queue, indicator, target.
struct SquadOrderUsePower { FNameRaw nmPower; void* pPawn; int32_t nQueue; uint32_t bShowIndicator; void* pDesiredTarget; };
static_assert(offsetof(SquadOrderUsePower, pPawn) == 0x08 && offsetof(SquadOrderUsePower, nQueue) == 0x10 &&
              offsetof(SquadOrderUsePower, pDesiredTarget) == 0x18, "SquadOrderUsePower layout (LE2)");
struct PlotGetBool { int32_t nIndex; uint32_t ReturnValue; };                       // UBioGlobalVariableTable_execGetBool_Parms
// v0.19.71 (the squad menu's outfits): UBioGlobalVariableTable_execGetIntByName_Parms / _execSetIntByName_Parms (SDK LE2 SFXGame_f_structs.h)
struct PlotGetIntByName { FNameRaw nmLabel; int32_t ReturnValue; };
struct PlotSetIntByName { FNameRaw nmLabel; int32_t nValue; };
// v0.19.72 (Gear; SDK LE2 SFXGame_f_structs.h, padded past the listed locals): SFXPlayerSquadLoadoutData.CanHenchmanUseWeaponClass2 /
// FindWeaponClass (statics, called on the class default object), BioPawn.CreateWeapon (ReplaceWeapon of the class's group).
struct CanHenchUseWeapon { FNameRaw HenchTag; FNameRaw WeaponClassName; uint32_t ReturnValue; uint8_t pad[0x40]; };
struct FindWeaponClass { FNameRaw WeaponClassName; void* ReturnValue; uint8_t pad[0x40]; };
struct BioPawnCreateWeapon { void* WeaponClass; uint32_t bEquipWeapon; uint32_t ReturnValue; uint8_t pad[0x20]; };
static_assert(offsetof(CanHenchUseWeapon, ReturnValue) == 0x10 && offsetof(FindWeaponClass, ReturnValue) == 0x08 && offsetof(BioPawnCreateWeapon, ReturnValue) == 0x0C, "loadout parms (LE2)");
// v0.19.138 (heavy weapons, research): ABioPawn_eventSetWeaponImmediately_Parms (SDK LE2 SFXGame_f_structs.h; locals padded)
struct SetWeaponImmediately { void* cWeapon; uint32_t ReturnValue; uint8_t pad[0x20]; };
// v0.19.146 (the squad menu's weapon names): ASFXWeapon_execGetPrettyName_Parms (SDK LE2 SFXGame_f_structs.h: ReturnValue 0x00 FString, then
// locals I, nDamage, nResearch, oWorldInfo to 0x24; padded). A static function (SFXGame.txt #26036), called on the class default object.
struct WeaponPrettyName { FStringRaw ReturnValue; uint8_t locals[0x30]; };
static_assert(offsetof(WeaponPrettyName, ReturnValue) == 0x00 && sizeof(FStringRaw) == 0x10, "GetPrettyName parms (LE2)");
static_assert(offsetof(SetWeaponImmediately, ReturnValue) == 0x08, "SetWeaponImmediately parms (LE2)");
// v0.19.140 (the swap key for a squadmate): ABioPawn_execIsSwitchingWeapons_Parms (SDK LE2 SFXGame_f_structs.h)
struct IsSwitchingWeapons { uint32_t bBlendOut; uint32_t ReturnValue; };
static_assert(offsetof(IsSwitchingWeapons, ReturnValue) == 0x04, "IsSwitchingWeapons parms (LE2)");
// v0.19.143: AInventoryManager_execRemoveFromInventory_Parms (SDK LE2 Engine_f_structs.h; a local Item after it, padded)
struct RemoveFromInventory { void* ItemToRemove; uint8_t pad[0x10]; };
static_assert(offsetof(PlotGetIntByName, ReturnValue) == 0x08 && sizeof(PlotSetIntByName) == 0x0C, "BioGlobalVariableTable Get/SetIntByName layout (LE2)");
struct FSaveDescriptorRaw { FStringRaw Career; FStringRaw SaveName; int32_t Index; uint8_t Type; uint8_t pad[3]; };   // FSFXSaveDescriptor
static_assert(sizeof(FSaveDescriptorRaw) == 0x28, "FSFXSaveDescriptor size");
struct GetCurrentSaveDescriptor { FSaveDescriptorRaw ReturnValue; };   // v0.21.82: USFXEngine_execGetCurrentSaveDescriptor_Parms (native)
struct ScriptDelegate { void* Object; FNameRaw FunctionName; };
// USFXEngine_execQueueSaveGameCommand_Parms: Action (1 = load), descriptor at +4, callback at +0x2C. LE2's load menu
// passes its own UI callback; the load itself happens in the native command (SFXSFHandler_Load.Callback_ConfirmLoadGame).
struct QueueSaveGameCommand { uint8_t Action; uint8_t pad[3]; FSaveDescriptorRaw SaveDescriptor; ScriptDelegate Callback; };
static_assert(offsetof(QueueSaveGameCommand, SaveDescriptor) == 0x04 && offsetof(QueueSaveGameCommand, Callback) == 0x2C, "QueueSaveGameCommand layout");
// v0.16.8 Stage 1 run 4 probes
struct IsHostile { void* Other; uint32_t ReturnValue; };                           // APawn_execIsHostile_Parms (native)
static_assert(offsetof(IsHostile, ReturnValue) == 0x08, "IsHostile layout (LE2)");
struct IsInCombat { uint32_t bForceCheck; uint32_t ReturnValue; };                  // AController_eventIsInCombat_Parms
static_assert(offsetof(IsInCombat, ReturnValue) == 0x04, "IsInCombat layout (LE2)");
// v0.19.147: ASFXGame_execGetSimpleString_Parms (SDK LE2 SFXGame_f_structs.h: StrRef 0x00, bParse 0x04, ReturnValue 0x08); static native
struct GetSimpleString { int32_t StrRef; uint32_t bParse; FStringRaw ReturnValue; };
static_assert(offsetof(GetSimpleString, ReturnValue) == 0x08, "GetSimpleString parms (LE2)");
struct BoolReturn { uint32_t ReturnValue; };                                        // Pawn.IsDead
struct CanStartPower { void* oCaster; uint32_t ReturnValue; };                      // v0.21.90: BioPowerScript.CanStartPower
static_assert(offsetof(CanStartPower, ReturnValue) == 0x08, "CanStartPower layout (LE2)");
struct ObjectReturn { void* ReturnValue; };                                         // BioAiController.GetTarget, BioPawn.GetShields
struct ConvReply { int32_t nReply; uint32_t ReturnValue; };                          // UBioConversation_execQueueReply/SelectReply_Parms
// ABioBaseSquad_eventAddMember_Parms (v0.19.0: a squadmate handed back by a client's PlayerController left the squad)
struct SquadAddMember { void* Pawn; uint32_t bCheckPlaypens; int32_t ReturnValue; };
static_assert(offsetof(SquadAddMember, ReturnValue) == 0x0C, "BioBaseSquad.AddMember layout (LE2)");
static_assert(offsetof(ConvReply, ReturnValue) == 0x04, "QueueReply layout (LE2)");
// v0.19.0 voting: UBioConversation_execGetReplyParaphraseText/GetReplyText/GetReplyGUIStyle_Parms (index = the wheel's
// reply index, as QueueReply's; GUI style 4 = GUI_STYLE_ILLEGAL, a greyed-out reply)
struct ReplyParaphrase { int32_t nIndex; FStringRaw ReturnValue; };
static_assert(offsetof(ReplyParaphrase, ReturnValue) == 0x04, "GetReplyParaphraseText layout (LE2)");
struct ReplyText { int32_t nIndex; uint32_t bParse; FStringRaw ReturnValue; };
static_assert(offsetof(ReplyText, ReturnValue) == 0x08, "GetReplyText layout (LE2)");
struct ReplyStyle { int32_t nIndex; uint8_t ReturnValue; uint8_t pad[3]; };
static_assert(offsetof(ReplyStyle, ReturnValue) == 0x04, "GetReplyGUIStyle layout (LE2)");
struct Revive { void* User; };                                                      // ASFXPawn_Henchman_execRevive_Parms (-> Resurrect(1.0, FALSE))
// ASFXDoor_eventSetDoorState_Parms: ToState byte, User at 4 (pack 4), bInstantTransition at 0xC.
struct SetDoorState { uint8_t ToState; uint8_t pad[3]; void* User; uint32_t bInstantTransition; };
struct DoorOnUse { void* User; };   // v0.21.126: ASFXDoor_execOnUse_Parms (SFXGame_f_structs.h, LE2)
static_assert(sizeof(DoorOnUse) == 0x08, "DoorOnUse layout (LE2)");
// v0.21.186: UBioSeqAct_SkillGame_Base_execOnSuccess_Parms (SFXGame_f_structs.h, LE2): int nRemainingResources
struct SkillGameSuccess { int32_t nRemainingResources; };
static_assert(sizeof(SkillGameSuccess) == 0x04, "SkillGameSuccess layout (LE2)");
// v0.21.126: USFXSeqAct_ChooseLoadoutBase_execCharacterMenuHandler_Parms (SFXGame_f_structs.h, LE2): bAPressed false = Exit (m_bFinished)
struct ChooseLoadoutMenu { uint32_t bAPressed; int32_t nContext; };
static_assert(sizeof(ChooseLoadoutMenu) == 0x08, "ChooseLoadoutMenu layout (LE2)");
static_assert(offsetof(SetDoorState, User) == 0x04 && offsetof(SetDoorState, bInstantTransition) == 0x0C, "SetDoorState layout (LE2)");
// v0.19.0 co-op loop (Engine_f_structs.h / SFXGame_f_structs.h, LE2)
struct SetRotation { FRotatorRaw NewRotation; uint32_t ReturnValue; };             // AActor_execSetRotation_Parms
static_assert(offsetof(SetRotation, ReturnValue) == 0x0C, "SetRotation layout (LE2)");
struct GetPlayerViewPoint { FVectorRaw out_Location; FRotatorRaw out_Rotation; };   // AController_eventGetPlayerViewPoint_Parms (v0.19.51)
static_assert(sizeof(GetPlayerViewPoint) == 0x18, "GetPlayerViewPoint layout (LE2)");
// v0.19.22 (docs/LE2/WORKLIST_2026-10-31): ABioPawn_execIsHostile_Parms (LExSDK LE2 SFXGame_f_structs.h; BioPawn.IsHostile(Pawn), native)
struct PawnIsHostile { void* Other; uint32_t ReturnValue; };
static_assert(offsetof(PawnIsHostile, ReturnValue) == 0x08, "BioPawn.IsHostile layout (LE2)");
struct SetSkeletalMesh { void* NewMesh; uint32_t bKeepSpaceBases; uint32_t InbAlwaysUseInstanceWeights; };   // v0.19.106
static_assert(sizeof(SetSkeletalMesh) == 0x10, "SetSkeletalMesh layout (LE2)");
struct SetMaterial { int32_t ElementIndex; void* Material; };                   // v0.19.106 (UMeshComponent, pack 4)
static_assert(offsetof(SetMaterial, Material) == 0x04, "SetMaterial layout (LE2)");
struct SetHidden { uint32_t bNewHidden; };                                         // AActor_execSetHidden_Parms
// v0.19.115 (O6, a client's hit feedback): ABioPlayerController.QueueDamageIndicator(Pawn oPawn) (native), and
// ASFXPlayerCamera_execAddScreenShake_Parms: one FScreenShakeStruct (0x70, SFXGame_structs.h LE2)
struct QueueDamageIndicator { void* oPawn; };
struct AddScreenShake { uint8_t Shake[0x70]; };
static_assert(sizeof(AddScreenShake) == 0x70, "FScreenShakeStruct (LE2)");
struct SetCollision { uint32_t bNewColActors; uint32_t bNewBlockActors; uint32_t bNewIgnoreEncroachers; };   // AActor_execSetCollision_Parms
struct SetPhysics { uint8_t newPhysics; uint8_t pad[3]; };                         // AActor_execSetPhysics_Parms
// v0.19.67 (ME3 v0.18.47 back-port): APawn_execStopFire_Parms (SDK LE2 Engine_f_structs.h)
struct PawnStopFire { uint8_t FireModeNum; };
// v0.19.67 (ME3 v0.18.28 A1 back-port): APlayerController_eventClientSetCameraFade_Parms (SDK LE2 Engine_f_structs.h)
struct ClientSetCameraFade { uint32_t bEnableFading; uint8_t FadeColor[4]; float FadeAlpha[2]; float FadeTime; };
static_assert(sizeof(ClientSetCameraFade) == 0x14 && offsetof(ClientSetCameraFade, FadeTime) == 0x10, "PlayerController.ClientSetCameraFade layout (LE2)");
static_assert(sizeof(PawnStopFire) == 1, "Pawn.StopFire layout (LE2)");
// v0.21.28 (automation item 3, the probe's `shoot`): APlayerController_execStartFire_Parms / _execStopFire_Parms (SDK LE2
// Engine_f_structs.h:12210/12217; ME2 dump Engine.txt #3999/#4001: script exec functions that call Pawn.StartFire/StopFire)
struct PCFireMode { uint8_t FireModeNum; };
static_assert(sizeof(PCFireMode) == 1, "PlayerController.StartFire/StopFire layout (LE2)");
struct FTraceHitInfoRaw { uint8_t bytes[0x28]; };                                  // Engine.Actor.TraceHitInfo (0x28)
// APawn_eventTakeDamage_Parms (BioPawn overrides it): Damage, InstigatedBy at 4 (pack 4), HitLocation 0xC, Momentum 0x18,
// DamageType 0x24, HitInfo 0x2C, DamageCauser 0x54.
struct TakeDamage { float Damage; void* InstigatedBy; FVectorRaw HitLocation; FVectorRaw Momentum; void* DamageType; FTraceHitInfoRaw HitInfo; void* DamageCauser; };
static_assert(offsetof(TakeDamage, InstigatedBy) == 0x04 && offsetof(TakeDamage, HitLocation) == 0x0C && offsetof(TakeDamage, DamageType) == 0x24 &&
              offsetof(TakeDamage, HitInfo) == 0x2C && offsetof(TakeDamage, DamageCauser) == 0x54, "TakeDamage layout (LE2)");
struct Resurrect { float PercentOfHealthRegained; uint32_t bIsInstantaneous; uint32_t ReturnValue; };   // BioPawn / SFXPawn_Henchman.Resurrect
static_assert(offsetof(Resurrect, ReturnValue) == 0x08, "Resurrect layout (LE2)");
struct CanSave { FStringRaw Reason; uint32_t ReturnValue; };                       // ABioPlayerController_eventCanSave_Parms
static_assert(offsetof(CanSave, ReturnValue) == 0x10, "CanSave layout (LE2)");
struct NoParms { uint8_t unused[8]; };                                             // QuickSave, ApplyTacticalOrders (locals only)
// v0.21.97: ABioPlayerController_execSaveGame_Parms: SaveIndex 0x00 (the local SFXSaveDescriptor 0x04..0x2C is the frame's, padded here)
struct PCSaveGame { int32_t SaveIndex; uint8_t locals[0x2C]; };
static_assert(offsetof(PCSaveGame, SaveIndex) == 0x00 && sizeof(PCSaveGame) == 0x30, "BioPlayerController.SaveGame layout (LE2)");
// v0.19.175 (other players' cover, DECISIONS dd130618): ABioPawn_execSetCoverInfo_Parms, ABioPawn_eventSetCoverAction_Parms /
// execSetCoverType (one byte), ACoverLink_eventClaim_Parms, ACoverLink_execGetSlotLocation_Parms (SFXGame/Engine_f_structs.h LE2)
struct SetCoverInfo { void* Link; int32_t SlotIdx; int32_t LeftIdx; int32_t RightIdx; float SlotPct; };
static_assert(offsetof(SetCoverInfo, SlotIdx) == 0x08 && offsetof(SetCoverInfo, SlotPct) == 0x14, "SetCoverInfo layout (LE2)");
struct CoverByte { uint8_t Value; uint8_t pad[7]; };
struct CoverLinkClaim { void* NewClaim; int32_t SlotIdx; uint32_t ReturnValue; };
static_assert(offsetof(CoverLinkClaim, SlotIdx) == 0x08 && offsetof(CoverLinkClaim, ReturnValue) == 0x0C, "CoverLink.Claim layout (LE2)");
struct CoverLinkUnClaim { void* OldClaim; int32_t SlotIdx; uint32_t bUnclaimAll; uint32_t ReturnValue; };
static_assert(offsetof(CoverLinkUnClaim, ReturnValue) == 0x10, "CoverLink.UnClaim layout (LE2)");
struct OrbitalGetGameData { void* ReturnValue; uint8_t locals[0x40]; };          // USFXGameModeOrbital_execGetGameData_Parms
struct SphereToPlanePos { FVectorRaw vSphere; float SphereRadius; FVectorRaw ReturnValue; uint8_t locals[0x20]; };   // UBioPlanet_execSphereToPlanePos_Parms
static_assert(offsetof(SphereToPlanePos, SphereRadius) == 0x0C && offsetof(SphereToPlanePos, ReturnValue) == 0x10, "SphereToPlanePos layout (LE2)");
struct SetActiveChild { int32_t ChildIndex; float BlendTime; };                    // UAnimNodeBlendList_execSetActiveChild_Parms (Engine_f_structs.h LE2)
struct SaveProbeImpact { FVectorRaw vImpact; uint32_t pad; };
struct LoadProbeImpacts { TArrayRaw vImpacts; };                                   // UBioPlanet_execLoadProbeImpacts_Parms (out array<Vector>)                       // UBioPlanet_execSaveProbeImpact_Parms
// v0.21.73: FCovPosInfo (Engine_structs.h LE2, 0x38, packed pointer at 0x24) and BioPlayerController.FindPlayerCover / TryAcquireCover
// (the script function's locals follow its return value: 0x50 in all)
struct FindPlayerCover { float Location[3], Normal[3], Tangent[3]; uint32_t Link[2]; int32_t LtSlotIdx, RtSlotIdx; float LtToRtPct;
                         uint32_t bUseRotation; uint32_t ReturnValue; };
static_assert(offsetof(FindPlayerCover, Link) == 0x24 && offsetof(FindPlayerCover, LtSlotIdx) == 0x2C && offsetof(FindPlayerCover, LtToRtPct) == 0x34 &&
              offsetof(FindPlayerCover, bUseRotation) == 0x38 && offsetof(FindPlayerCover, ReturnValue) == 0x3C, "BioPlayerController.FindPlayerCover (LE2)");
struct TryAcquireCover { uint32_t ReturnValue; uint8_t locals[0x5C]; };
struct GetSlotRotation { int32_t SlotIdx; uint32_t bForceUseOffset; FRotatorRaw ReturnValue; };   // ACoverLink_execGetSlotRotation_Parms
static_assert(offsetof(GetSlotRotation, ReturnValue) == 0x08, "CoverLink.GetSlotRotation layout (LE2)");
struct GetSlotLocation { int32_t SlotIdx; uint32_t bForceUseOffset; FVectorRaw ReturnValue; };
static_assert(offsetof(GetSlotLocation, ReturnValue) == 0x08, "CoverLink.GetSlotLocation layout (LE2)");
// ASFXAI_Core_execUsePowerOnTarget_Parms: the Disabled state's version casts on a target (a puppet's AI is Disabled).
struct UsePowerOnTarget { FNameRaw nmPowerToUse; void* oTarget; ScriptDelegate PowerDelegate; uint32_t bIgnoreSuppression; };
static_assert(offsetof(UsePowerOnTarget, oTarget) == 0x08 && offsetof(UsePowerOnTarget, PowerDelegate) == 0x10 &&
              offsetof(UsePowerOnTarget, bIgnoreSuppression) == 0x20, "UsePowerOnTarget layout (LE2)");
struct PlotSetBool { int32_t nIndex; uint32_t bValue; uint32_t bEvaluateAchievement; };   // UBioGlobalVariableTable_execSetBool_Parms
struct PlotSetInt { int32_t nIndex; int32_t nValue; };
struct PlotSetFloat { int32_t nIndex; float fValue; };
struct PlotGetInt { int32_t nIndex; int32_t ReturnValue; };
struct PlotGetFloat { int32_t nIndex; float ReturnValue; };
// USequenceEvent_execCheckActivate_Parms (LE2: no bSFXForceThisFrame, return at 0x28)
// USeqEvent_Touch_execCheckTouchActivate_Parms, the same for CheckUnTouchActivate (Engine_f_structs.h LE2)
struct CheckTouchActivate { void* InOriginator; void* InInstigator; uint32_t bTest; uint32_t ReturnValue; };
static_assert(offsetof(CheckTouchActivate, bTest) == 0x10 && offsetof(CheckTouchActivate, ReturnValue) == 0x14, "CheckTouchActivate layout (LE2)");
struct CheckActivate { void* InOriginator; void* InInstigator; uint32_t bTest; TArrayRaw ActivateIndices; uint32_t bPushTop; uint32_t ReturnValue; };
static_assert(offsetof(CheckActivate, ActivateIndices) == 0x14 && offsetof(CheckActivate, bPushTop) == 0x24 &&
              offsetof(CheckActivate, ReturnValue) == 0x28, "CheckActivate layout (LE2)");
struct ForceActivateInput { int32_t InputIdx; };
struct InterpSetPosition { float NewPosition; uint32_t bJump; };   // v0.21.203: SeqAct_Interp.SetPosition
static_assert(sizeof(InterpSetPosition) == 8, "USeqAct_Interp_execSetPosition_Parms (SDK LE2 Engine_f_structs.h)");
// BioPawn.FinishAnimControl(InterpGroup InInterpGroup) (SFXGame.txt #8447): back to the pawn's own anim sets (v0.19.80)
struct FinishAnimControl { void* InInterpGroup; };
static_assert(sizeof(FinishAnimControl) == 0x08, "FinishAnimControl layout (LE2)");
// AActor_execSpawn_Parms (v0.19.1 R1.4 stand-ins; LE3 has no pActorType)
struct ActorSpawn {
    void* SpawnClass; void* SpawnOwner; FNameRaw SpawnTag; FVectorRaw SpawnLocation; FRotatorRaw SpawnRotation;
    void* ActorTemplate; void* pActorType; uint32_t bNoCollisionFail; uint32_t bFindSafeLocation; void* ReturnValue;
};
static_assert(offsetof(ActorSpawn, SpawnLocation) == 0x18 && offsetof(ActorSpawn, ActorTemplate) == 0x30 &&
              offsetof(ActorSpawn, bNoCollisionFail) == 0x40 && offsetof(ActorSpawn, ReturnValue) == 0x48, "Actor.Spawn layout (LE2)");
// v0.19.147 (probe hammer drive/leave; SDK LE2 Engine_f_structs.h): AVehicle_execTryToDrive_Parms, AVehicle_eventDriverLeave_Parms (locals padded)
// v0.19.149 (probe galaxy; SDK LE2 SFXGame_f_structs.h): ASFXInventoryManager_execGetResource_Parms / _execAdjustResource_Parms (locals padded)
struct GetResource { uint8_t eInvResType; uint8_t pad0[3]; int32_t ReturnValue; uint8_t pad[0x20]; };
struct AdjustResource { uint8_t eInvResType; uint8_t pad0[3]; int32_t Amount; uint32_t bShowNotification; uint32_t bIgnoreBudget; uint8_t pad[0x20]; };
static_assert(offsetof(GetResource, ReturnValue) == 0x04 && offsetof(AdjustResource, bIgnoreBudget) == 0x0C, "inventory resource parms (LE2)");
struct TryToDrive { void* P; uint32_t ReturnValue; uint8_t pad[0x20]; };
// v0.21.102 (002722, the coordinator's probe: enemies never attack a co-op Hammerhead): Engine.Pawn.IsValidTargetFor (native;
// APawn_execIsValidTargetFor_Parms: C 0x0, ReturnValue 0x8) and BioAiController.AddEnemy (event; ABioAiController_eventAddEnemy_Parms:
// NewEnemy 0x0, BroadcastSquad 0x8, bForceNotice 0x10, bSkipBroadcast 0x14, ReturnValue 0x18, locals to 0x2C). SDK LE2 f_structs.
struct IsValidTargetFor { void* C; uint32_t ReturnValue; uint32_t pad; };
// v0.21.102 (n18, me2-qa 002723): SFXGameContent.SFXCombatStateData.RequestSpawn(Name nmRequesterName, array<Actor> aoSpawnPoints)
// (ME2 dump, e.g. BioD_ArvLvl1_650Cells.txt #120-#123; not in the SDK, which has no SFXGameContent): parms in declaration order
struct RequestSpawn { FNameRaw nmRequesterName; TArrayRaw aoSpawnPoints; };
static_assert(offsetof(RequestSpawn, aoSpawnPoints) == 0x08 && sizeof(RequestSpawn) == 0x18, "SFXCombatStateData.RequestSpawn parms (LE2)");
static_assert(offsetof(IsValidTargetFor, ReturnValue) == 0x08, "Pawn.IsValidTargetFor parms (LE2)");
struct AddEnemy { void* NewEnemy; FNameRaw BroadcastSquad; uint32_t bForceNotice; uint32_t bSkipBroadcast; uint32_t ReturnValue; uint8_t locals[0x14]; };
static_assert(offsetof(AddEnemy, ReturnValue) == 0x18 && sizeof(AddEnemy) == 0x30, "BioAiController.AddEnemy parms (LE2)");
struct SetPreferredTarget { void* oTarget; };   // v0.21.105: ABioAiController_execSetPreferredTarget_Parms (SFXGame_f_structs.h LE2)
// v0.21.108 (A4 split fire, DECISIONS 9b3c048b): AController_execLineOfSightTo_Parms (Engine_f_structs.h LE2): Other 0x0,
// chkLocation 0x8 (optional; zero = the pawn's own eyes), bTryAlternateTargetLoc 0x14, ReturnValue 0x18
struct LineOfSightTo { void* Other; FVectorRaw chkLocation; uint32_t bTryAlternateTargetLoc; uint32_t ReturnValue; uint8_t pad[0x10]; };
static_assert(offsetof(LineOfSightTo, bTryAlternateTargetLoc) == 0x14 && offsetof(LineOfSightTo, ReturnValue) == 0x18, "Controller.LineOfSightTo parms (LE2)");
struct DriverLeave { uint32_t bForceLeave; uint32_t ReturnValue; uint8_t pad[0x30]; };
static_assert(offsetof(TryToDrive, ReturnValue) == 0x08 && offsetof(DriverLeave, ReturnValue) == 0x04, "vehicle parms (LE2)");
// AActor_execSetBase_Parms (v0.19.1: undo a local attach of the squadmate a client controls)
struct ForceUpdate { uint32_t bTransformOnly; };                                    // v0.21.227: ActorComponent.ForceUpdate (Engine_f_structs.h LE2)
struct SetBase { void* NewBase; FVectorRaw NewFloor; void* SkelComp; FNameRaw AttachName; };
static_assert(offsetof(SetBase, SkelComp) == 0x14 && offsetof(SetBase, AttachName) == 0x1C, "SetBase layout (LE2)");
constexpr uint8_t PHYS_Falling = 2;
constexpr uint8_t PHYS_Flying = 4;   // v0.21.328 (EPhysics, SDK LE2 Engine_classes.h)
// APawn_execFlashLocationUpdated_Parms: a shot's effects on a pawn (WeaponFired -> the weapon's PlayFireEffects; zero = stop)
struct FlashLocationUpdated { void* InWeapon; FVectorRaw InFlashLocation; uint32_t bViaReplication; };
static_assert(offsetof(FlashLocationUpdated, InFlashLocation) == 0x08 && offsetof(FlashLocationUpdated, bViaReplication) == 0x14, "FlashLocationUpdated layout (LE2)");
// APlayerController_execClientUpdateLevelStreamingStatus_Parms (a streaming level by package name)
struct UpdateLevelStreaming { FNameRaw PackageName; uint32_t bNewShouldBeLoaded; uint32_t bNewShouldBeVisible; uint32_t bNewShouldBlockOnLoad; };
static_assert(offsetof(UpdateLevelStreaming, bNewShouldBlockOnLoad) == 0x10, "ClientUpdateLevelStreamingStatus layout (LE2)");
// ABioAiController_eventPlayerActivate_Parms: talking to an NPC (fires its BioSeqEvt_OnPlayerActivate events)
struct PlayerActivate { void* Target; uint32_t ReturnValue; };
static_assert(offsetof(PlayerActivate, ReturnValue) == 0x08, "PlayerActivate layout (LE2)");
// ABioPawn_eventDied_Parms (v0.19.0: a lethal report the game's TakeDamage refused)
struct Died { void* Killer; void* DamageType; FVectorRaw HitLocation; uint32_t ReturnValue; };
static_assert(offsetof(Died, HitLocation) == 0x10 && offsetof(Died, ReturnValue) == 0x1C, "Died layout (LE2)");                                   // USequenceOp_execForceActivateInput_Parms
struct TriggerEventClass { void* InEventClass; void* InInstigator; int32_t ActivateIndex; uint32_t bTest; TArrayRaw ActivatedEvents; uint32_t ReturnValue; };
static_assert(offsetof(TriggerEventClass, ActivatedEvents) == 0x18 && offsetof(TriggerEventClass, ReturnValue) == 0x28, "TriggerEventClass layout (LE2)");
// AActor_execTrace_Parms
// v0.19.103 (P102-1: the copy's explore locomotion ignores velocity/acceleration): SFXAI_NativeBase.MoveTowardLocation (native)
struct MoveTowardLocation { FVectorRaw vLocation; float fOffset; };
// v0.19.124 (O2): SFXGame_f_structs.h LE2 USFXModule_Locomotion_execSetAcceleration_Parms / _execSetDesiredRotation_Parms
// v0.19.133: Engine_f_structs.h LE2 AActor_eventTouch_Parms / AActor_eventUnTouch_Parms
struct TouchEvent { void* Other; void* OtherComp; FVectorRaw HitLocation; FVectorRaw HitNormal; };
static_assert(sizeof(TouchEvent) == 0x28 && offsetof(TouchEvent, HitNormal) == 0x1C, "Actor.Touch parms (LE2)");
struct UnTouchEvent { void* Other; };
struct ReattachComponent { void* ComponentToReattach; };   // v0.21.315: AActor_execReattachComponent_Parms (native)
static_assert(sizeof(ReattachComponent) == 0x8, "Actor.ReattachComponent parms (LE2)");
struct ForceUpdateComponents { uint32_t bCollisionUpdate; uint32_t bTransformOnly; };   // v0.21.222: AActor_execForceUpdateComponents_Parms (native)
struct VolumeEncompasses { void* Other; uint32_t ReturnValue; uint32_t pad; };   // v0.21.220: AVolume_execEncompasses_Parms (native)
static_assert(offsetof(VolumeEncompasses, ReturnValue) == 0x08, "Volume.Encompasses parms (LE2)");
struct LocomotionSetAcceleration { FVectorRaw Acceleration; };
struct LocomotionSetDesiredRotation { FRotatorRaw DesiredRotation; };
static_assert(sizeof(LocomotionSetAcceleration) == 0xC && sizeof(LocomotionSetDesiredRotation) == 0xC, "SFXModule_Locomotion parms (LE2)");
static_assert(sizeof(MoveTowardLocation) == 0x10, "MoveTowardLocation layout (LE2 SDK SFXGame_f_structs.h)");
struct ActorTrace { FVectorRaw HitLocation; FVectorRaw HitNormal; FVectorRaw TraceEnd; FVectorRaw TraceStart; uint32_t bTraceActors;
                    FVectorRaw Extent; FTraceHitInfoRaw HitInfo; int32_t ExtraTraceFlags; int32_t ExtraProgrammerFlags; void* ReturnValue; };
static_assert(offsetof(ActorTrace, bTraceActors) == 0x30 && offsetof(ActorTrace, HitInfo) == 0x40 && offsetof(ActorTrace, ReturnValue) == 0x70, "Trace layout (LE2)");
struct RemovePanel { void* oPanel; uint32_t bReportUsage; uint32_t ReturnValue; };   // v0.21.175: UBioSFManager_execRemovePanel_Parms (native)
static_assert(offsetof(RemovePanel, bReportUsage) == 0x08 && offsetof(RemovePanel, ReturnValue) == 0x0C, "RemovePanel layout (LE2)");
struct InvokeMethod { FStringRaw sMethodName; };            // v0.21.78: UBioSFPanel_execInvokeMethod_Parms (native)
static_assert(sizeof(InvokeMethod) == 0x10, "InvokeMethod layout (LE2)");
struct BlackScreenHide { uint32_t bWithFade; };   // v0.19.11: UBioSFHandler_BlackScreen_execHide_Parms (native)
static_assert(sizeof(BlackScreenHide) == 0x04, "BlackScreen Hide layout (LE2)");
struct DoCustomAction { uint8_t NewAction; };      // v0.19.11: ASFXAI_Core_eventDoCustomAction_Parms
static_assert(sizeof(DoCustomAction) == 0x01, "DoCustomAction layout (LE2)");
// v0.19.73: ABioPawn_execPlayAnimatedReaction_Parms (SFXGame_f_structs.h LE2; script function, locals AI/Action/CurrentAction
// follow at 0x58, room kept for them)
struct PlayAnimatedReaction { uint8_t CustomAction; uint8_t pad0[3]; void* InstigatedBy; uint32_t bPlayImpact; FVectorRaw HitLocation;
                              FVectorRaw HitNormal; FTraceHitInfoRaw HitInfo; uint32_t bDeathReaction; uint32_t ReturnValue; void* locals[4]; };
static_assert(offsetof(PlayAnimatedReaction, InstigatedBy) == 0x04 && offsetof(PlayAnimatedReaction, bPlayImpact) == 0x0C &&
              offsetof(PlayAnimatedReaction, HitLocation) == 0x10 && offsetof(PlayAnimatedReaction, HitInfo) == 0x28 &&
              offsetof(PlayAnimatedReaction, bDeathReaction) == 0x50 && offsetof(PlayAnimatedReaction, ReturnValue) == 0x54, "PlayAnimatedReaction layout (LE2)");
// v0.19.12: USFXTreasureUseModule_execOnUsed_Parms / _execSetTargetable_Parms (the rest are locals; room kept for them)
struct TreasureOnUsed { void* User; uint32_t locals[8]; };
static_assert(offsetof(TreasureOnUsed, User) == 0x00, "TreasureUseModule.OnUsed layout (LE2)");
struct TreasureSetTargetable { uint32_t bTargetable; uint8_t locals[0x40]; };
static_assert(offsetof(TreasureSetTargetable, bTargetable) == 0x00, "TreasureUseModule.SetTargetable layout (LE2)");
// v0.19.13 (Track 3 item 4): UBioSFHandler_PartySelection_execFinalizeParty_Parms (+ the local oGV; room to spare),
// UMassEffectGuiManager_execShowPartySelect_Parms (+ locals), UBioSFManager_execGetPanelByTag_Parms (native)
struct FinalizeParty { uint32_t bAPressed; int32_t nContext; uint8_t locals[0x40]; };
static_assert(offsetof(FinalizeParty, nContext) == 0x04 && offsetof(FinalizeParty, locals) == 0x08, "FinalizeParty layout (LE2)");
struct ShowPartySelect { FNameRaw nmForcedHenchman; void* ReturnValue; uint8_t locals[0x40]; };
static_assert(offsetof(ShowPartySelect, ReturnValue) == 0x08, "ShowPartySelect layout (LE2)");
struct GetPanelByTag { FNameRaw nmMovieTag; void* ReturnValue; };
struct ToggleCombatOverride { uint32_t bCombatOverride; uint32_t bWasInCombat; uint32_t bNowInCombat; };   // v0.21.86: ASFXGame_execToggleCombatOverride_Parms (+ locals)
// v0.21.87: ABioPlayerController_execSetCinematicMode_Parms (+ locals Cnt, pPawn, pAI, pBWI and Engine's bAdjust*)
struct SetCinematicMode { uint32_t bInCinematicMode, bHidePlayer, bAffectsHUD, bAffectsMovement, bAffectsTurning, bAffectsButtons; uint8_t locals[0x28]; };
static_assert(offsetof(SetCinematicMode, bAffectsButtons) == 0x14, "SetCinematicMode layout (LE2)");
static_assert(offsetof(GetPanelByTag, ReturnValue) == 0x08, "GetPanelByTag layout (LE2)");
// v0.19.13 (WORKLIST_0400 Q4): UMassEffectGuiManager_execShowBlackScreen_Parms (+ room for locals)
struct GuiShowBlackScreen { uint32_t bWithFade; uint8_t locals[0x30]; };
static_assert(offsetof(GuiShowBlackScreen, locals) == 0x04, "MassEffectGuiManager.ShowBlackScreen layout (LE2)");
// v0.19.25 (item 7): ABioPawn_eventOnPowerOrdered_Parms, ABioPlayerController_eventCancelLastOrderedPower_Parms (+ its
// local); SquadOrderUsePower is above; USFXSFHandler_PowerWheel_execSetupPlayerPowers_Parms has none (NoParms)
struct PowerOrdered { FNameRaw nmPower; void* oTargetActor; };
static_assert(offsetof(PowerOrdered, oTargetActor) == 0x08, "BioPawn.OnPowerOrdered layout (LE2)");
struct CancelLastOrderedPower { void* oOrderedPawn; FNameRaw nmPower; void* oController; };
static_assert(offsetof(CancelLastOrderedPower, nmPower) == 0x08 && offsetof(CancelLastOrderedPower, oController) == 0x10,
              "BioPlayerController.CancelLastOrderedPower layout (LE2)");
// v0.19.31: SFXGameModeManager.EnableMode / DisableMode (SFXGame_f_structs.h: Mode 0x00, ModeSpecifier 0x04, local GameMode
// 0x0C). SFXGameModeDefault.EnterPowerWheel calls EnableMode(1), SFXGameModePowerWheel.ExitPowerWheel DisableMode(1).
struct GameModeChange { uint8_t Mode; FNameRaw ModeSpecifier; void* GameMode; };
static_assert(offsetof(GameModeChange, ModeSpecifier) == 0x04 && offsetof(GameModeChange, GameMode) == 0x0C && sizeof(GameModeChange) == 0x14,
              "SFXGameModeManager.EnableMode layout (LE2)");
// v0.19.33: SFXGame.SignalEndGame(optional stringref GameOverString) (SFXGame_f_structs.h: GameOverString 0x00).
struct SignalEndGame { int32_t GameOverString; uint8_t pad[0x2C]; };
// v0.19.53 (the 3 Nov session's C3/C5; SFXGame_f_structs.h): UBioPowerScript_eventOnImpact_Parms (a fake's buff on its own
// copy is let through) and UBioPlayerInput_execActivatePower_Parms (native; ApplyTacticalOrders' player cast, used for the
// look of our own squadmate's cast)
struct OnImpact { void* oCaster; float fCasterStability; void* oImpacted; int32_t nPreviouslyImpacted; uint32_t ReturnValue; };
static_assert(offsetof(OnImpact, oImpacted) == 0x0C && offsetof(OnImpact, nPreviouslyImpacted) == 0x14 && offsetof(OnImpact, ReturnValue) == 0x18,
              "BioPowerScript.OnImpact layout (LE2)");
struct ActivatePower { FNameRaw nmPower; void* oTarget; FVectorRaw vTargetLocation; FVectorRaw vOriginalCameraLocation;
                       FRotatorRaw rOriginalCameraRotation; uint32_t ReturnValue; };
static_assert(offsetof(ActivatePower, oTarget) == 0x08 && offsetof(ActivatePower, vTargetLocation) == 0x10 &&
              offsetof(ActivatePower, vOriginalCameraLocation) == 0x1C && offsetof(ActivatePower, rOriginalCameraRotation) == 0x28 &&
              offsetof(ActivatePower, ReturnValue) == 0x34 && sizeof(ActivatePower) == 0x38, "BioPlayerInput.ActivatePower layout (LE2)");
// v0.19.54 (QA 000648: ActivatePower said yes and nothing played): the AI's own cast path, SFXAI_Core.UsingPower.StartPower
// (SFXGame.txt): BioEpicPawnBehavior.SetCurrentPower, BioActorBehavior.AcquireActive(BioActivePower), BioActivePower
// SetTargetActor / SetTargetLocation / UpdatePowerOrder, BioActive.StartActiveFromScript (all native; SFXGame_f_structs.h).
struct SetCurrentPower { FNameRaw nmPower; float fCooldownRemaining; uint32_t ReturnValue; };
static_assert(offsetof(SetCurrentPower, fCooldownRemaining) == 0x08 && offsetof(SetCurrentPower, ReturnValue) == 0x0C, "SetCurrentPower layout (LE2)");
struct AcquireActive { void* clsActive; uint32_t bAutoStartActive; void* ReturnValue; };
static_assert(offsetof(AcquireActive, bAutoStartActive) == 0x08 && offsetof(AcquireActive, ReturnValue) == 0x0C, "AcquireActive layout (LE2)");
struct ActiveTargetActor { void* oTarget; };
struct ActiveTargetLocation { FVectorRaw vLocation; };
struct UpdatePowerOrder { uint32_t bOrderedByPlayer; uint32_t bIgnoreSuppression; };
struct StartActiveFromScript { uint32_t ReturnValue; };
// v0.19.118 (census N1): SFXGame_f_structs.h LE2 ABioWorldInfo_execSetStreamingState_Parms
struct SetStreamingState { FNameRaw StateName; uint32_t bValue; };
static_assert(sizeof(SetStreamingState) == 0xC && offsetof(SetStreamingState, bValue) == 0x8, "SetStreamingState layout (LE2)");
struct SetActorToNode { void* aInput; FNameRaw nmNodeName; };   // BioStage.SetActorToNode (v0.21.337)
static_assert(sizeof(SetActorToNode) == 0x10, "SDK LE2 ABioStage_execSetActorToNode_Parms");
} // namespace Parms
constexpr size_t ActorBehavior_CurrentModalActive = 0x00DC;   // UBioActive* m_oCurrentModalActive (UBioActorBehavior), transient
constexpr size_t ActivePower_Power = 0x009C;                  // UBioPower* m_oPower (UBioActivePower), transient
static_assert(ActorBehavior_CurrentModalActive == 0xDC && ActivePower_Power == 0x9C, "SDK LE2 BioActorBehavior / BioActivePower");
// v0.19.55 (QA 000653: the active stayed modal 1.5 s with no cast event): UBioActivePower's state (SFXGame_classes.h LE2).
constexpr size_t ActivePower_Caster = 0x00A4;               // APawn* m_oCaster
constexpr size_t ActivePower_CasterAsPC = 0x00BC;           // ABioPlayerController* m_oCasterAsPlayerController
constexpr size_t ActivePower_AnimSet = 0x00C4;              // UAnimSet* m_oAnimSet
constexpr size_t ActivePower_StateElapsed = 0x00D8;         // float m_fPowerStateElapsed
constexpr size_t ActivePower_MaxAnimWait = 0x00DC;          // float m_fMaxWaitTimeForAnimation
constexpr size_t ActivePower_CurAnimWait = 0x00E0;          // float m_fCurrentWaitTimeForAnimation
constexpr size_t ActivePower_Flags = 0x00EC;                // m_bCasterIsHenchman 0x1 ... m_bPlayAnimations 0x20, m_bAnimationReadyForPowerRelease 0x40,
                                                            // m_bReleaseAnimEnded 0x80, m_bWaitingForAnimationToStart 0x100, m_bPlayerOrderedPowerUse 0x2000
constexpr size_t ActivePower_State = 0x00F0;                // EBioPowerState: 0 DONE, 1 CASTING, 2 RELEASE, 3 FINISHING
static_assert(ActivePower_Caster == 0xA4 && ActivePower_CasterAsPC == 0xBC && ActivePower_AnimSet == 0xC4 && ActivePower_StateElapsed == 0xD8 &&
              ActivePower_Flags == 0xEC && ActivePower_State == 0xF0, "SDK LE2 BioActivePower state");

constexpr uint8_t GameMode_PowerWheel = 1;   // the EGameModes value EnterPowerWheel passes

// v0.19.58 (B3, user decision 4 Nov: store credits shared): the credits a store charges (SFXPlotTreasure.ChargeForTreasure ->
// the local PlayerController's Pawn.InvManager), the store's buy op and the treasure object (SFXGame_classes.h LE2).
constexpr size_t SFXInvManager_Credits = 0x0304;            // int Credits (ASFXInventoryManager)
constexpr size_t SFXInvManager_Medigel = 0x0308;            // int Medigel (ASFXInventoryManager; v0.21.83)
// v0.21.87: APlayerController.myHUD, its flag word with bCinematicMode, AHUD.bShowHUD (Engine_classes.h LE2)
constexpr size_t PC_MyHUD = 0x06D0;
constexpr size_t PC_CinematicFlags = 0x07A0;
constexpr uint32_t PC_bCinematicMode = 0x00020000;
constexpr size_t HUD_Flags = 0x05C0;
constexpr uint32_t HUD_bShowHUD = 0x00000002;
constexpr size_t SFXInvManager_Eezo = 0x030C;               // v0.21.85 (MissionComputerLE2): int Eezo, Iridium, Palladium, Platinum
constexpr size_t SFXInvManager_Iridium = 0x0310;
constexpr size_t SFXInvManager_Palladium = 0x0314;
constexpr size_t SFXInvManager_Platinum = 0x0318;
static_assert(SFXInvManager_Medigel + 4 == SFXInvManager_Eezo && SFXInvManager_Platinum == 0x318, "SDK LE2 ASFXInventoryManager minerals");
constexpr size_t AwardTreasure_State = 0x0100;              // int nState (UBioSeqAct_AwardTreasure): the treasure id
constexpr size_t AwardTreasure_Flags = 0x0104;              // bDiscount 0x1
constexpr size_t BioWorldInfo_SkipFlags = 0x0B0C;          // v0.21.298: m_bCinematicSkip 0x10, m_bDisableCinematicSkip 0x20
constexpr size_t BioWorldInfo_Treasure = 0x0AA4;            // USFXPlotTreasure* m_oTreasure (ABioWorldInfo)
static_assert(SFXInvManager_Credits == 0x304 && SFXInvManager_Medigel == 0x308 && AwardTreasure_State == 0x100 && AwardTreasure_Flags == 0x104 && BioWorldInfo_Treasure == 0xAA4,
              "SDK LE2 credits / BioSeqAct_AwardTreasure / m_oTreasure");
// v0.19.64 (000682): the kiosks' upgrades charge through SFXSeqAct_AwardResource (CREDITS, a negative amount) inside the item's
// SequenceReference, whose "ItemPurchased" output runs a BioSeqAct_PMExecuteTransition that grants the upgrade.
constexpr size_t BioPC_Flags0B7C = 0x0B7C;                  // v0.21.329: ABioPlayerController (SDK LE2 SFXGame_classes.h:5603-5626)
constexpr uint32_t BioPC_bStorming = 0x00000100;
constexpr size_t BioPC_bWantsToStorm = 0x0B81;              // byte, what SFXGameModeDefault.StormOn sets (SFXGame.txt:139596)
constexpr size_t FireWeaponAt_Pawn = 0x010C;                // v0.21.327: ABioPawn* oPawn (USFXSeqAct_FireWeaponAt, SDK LE2 SFXGame_classes.h:19807)
constexpr size_t AwardResource_TreasureType = 0x0100;        // byte TreasureType (USFXSeqAct_AwardResource), 2 = credits
constexpr uint8_t kTreasureTypeCredits = 2;
constexpr size_t SeqOutputLink_LinkDesc = 0x0010;            // FString (FSeqOpOutputLink)
constexpr uint32_t SeqOutputLink_bDisabled = 0x00000002;     // at SeqOutputLink_Flags
constexpr size_t PMExecuteTransition_Index = 0x0118;         // int m_nIndex (UBioSeqAct_PMBase): the plot transition id
static_assert(AwardResource_TreasureType == 0x100 && SeqOutputLink_LinkDesc == 0x10 && PMExecuteTransition_Index == 0x118,
              "SDK LE2 USFXSeqAct_AwardResource / FSeqOpOutputLink / BioSeqAct_PMBase");
// v0.19.66 (000692): a store item's "owned" plot bool (the list entry's ItemPlotBool variable).
constexpr size_t StoryManagerBool_Index = 0x00B4;            // int m_nIndex (UBioSeqVar_StoryManagerBool)
static_assert(StoryManagerBool_Index == 0xB4, "SDK LE2 UBioSeqVar_StoryManagerBool.m_nIndex");
// v0.19.59 (probe `store`): the store's choice screen op (UBioSeqAct_ShowChoiceGUI).
constexpr size_t ShowChoiceGUI_Handler = 0x0110;            // UBioSFHandler_ChoiceGUI* m_ChoiceGUIHandler (set while the screen is up)
constexpr size_t ShowChoiceGUI_SelectionIndex = 0x0140;     // int m_nSelectionIndex
static_assert(ShowChoiceGUI_Handler == 0x110 && ShowChoiceGUI_SelectionIndex == 0x140, "SDK LE2 BioSeqAct_ShowChoiceGUI");
// v0.19.61 (probe `store yes|no`, 000670): the store's "Purchase X? Yes/No" box is a BioSeqAct_ShowMessage whose
// MessageInputPressed is the box's input delegate (UBioSFHandler_MessageBox.__InputCallback__Delegate: FScriptDelegate,
// Object first).
constexpr size_t MessageBox_InputDelegateObject = 0x009C;   // UObject* __InputCallback__Delegate.Object (unaligned)
constexpr size_t SeqOp_Flags = 0x00D4;                      // bActive 0x1 (USequenceOp: the latent op is running)
static_assert(MessageBox_InputDelegateObject == 0x9C && SeqOp_Flags == 0xD4, "SDK LE2 BioSFHandler_MessageBox / SequenceOp.bActive");
constexpr size_t SeqOutputLink_ActivateDelay = 0x0030;       // v0.21.194: float (FSeqOpOutputLink, SDK LE2 Engine_structs.h)
constexpr size_t SeqInputLink_ActivateDelay  = 0x0024;       // v0.21.194: float (FSeqOpInputLink)
static_assert(SeqOutputLink_ActivateDelay + 4 == SeqOutputLink_Flags && SeqInputLink_ActivateDelay + 4 == SeqInputLink_Flags, "ActivateDelay sits before the flags word");
constexpr uint32_t SeqOp_bActive = 0x00000001;              // v0.21.186: USequenceOp.bActive : 1 in SeqOp_Flags (LE2 SDK Engine_classes.h)
// v0.19.63 (000675: `store yes` found no box): the delegate's FunctionName, the update delegate, and the op's own fields.
constexpr size_t MessageBox_InputDelegateName = 0x00A4;     // FName __InputCallback__Delegate.FunctionName
constexpr size_t MessageBox_UpdateDelegateObject = 0x00AC;  // UObject* __UpdateCallback__Delegate.Object
constexpr size_t ShowMessage_AButton = 0x0114;              // int srAButton (UBioSeqAct_ShowMessage)
constexpr size_t ShowMessage_BButton = 0x0118;              // int srBButton
constexpr size_t ShowMessage_DisplayTime = 0x011C;          // float fDisplayTime
constexpr size_t ShowMessage_Flags = 0x0128;                // bNoFade 0x1, m_bFinished 0x2, m_bAPressed 0x4, m_bWasPaused 0x8
static_assert(MessageBox_InputDelegateName == 0xA4 && MessageBox_UpdateDelegateObject == 0xAC && ShowMessage_AButton == 0x114 &&
              ShowMessage_DisplayTime == 0x11C && ShowMessage_Flags == 0x128, "SDK LE2 BioSFHandler_MessageBox / BioSeqAct_ShowMessage");
namespace Parms {
struct HideMessageBox { uint32_t bRemove; uint32_t bSkipFade; };                         // UBioSFHandler_MessageBox_execHideMessageBox_Parms
static_assert(sizeof(HideMessageBox) == 0x08, "HideMessageBox parms (LE2)");
struct MessageInputPressed { uint32_t bAPressed; int32_t nContext; };                    // UBioSeqAct_ShowMessage_execMessageInputPressed_Parms
static_assert(sizeof(MessageInputPressed) == 0x08, "MessageInputPressed parms (LE2)");
struct AwardTreasure { int32_t nTreasureId; uint32_t bDiscount; uint32_t ReturnValue; };   // USFXPlotTreasure_execAwardTreasure_Parms
static_assert(sizeof(AwardTreasure) == 0x0C, "AwardTreasure parms (LE2)");
struct ChoiceGUIInputPressed { uint32_t bAPressed; int32_t nContext; };                   // UBioSeqAct_ShowChoiceGUI_exec..._Parms
static_assert(sizeof(ChoiceGUIInputPressed) == 0x08, "ChoiceGUIInputPressed parms (LE2)");
// v0.21.120 (probe shepbody look): ASFXPawn_Player_execCopyPawnAppearance_Parms (SFXGame_f_structs.h LE2; the outfit screen's
// SFXSFHandler_Personalization.ApplyChanges calls it on the player pawn with the UI pawn)
struct CopyPawnAppearance { void* SourcePawn; };
static_assert(sizeof(CopyPawnAppearance) == 0x08, "CopyPawnAppearance parms (LE2)");
}
// v0.21.120: ABioPawn.MorphHead (UBioMorphFace*, SFXGame_classes.h LE2 0x0864, between HeadMesh and HairMesh). SFXPawn_Player's
// UpdateBodyAppearance takes the pawn type's m_oMorphFace when it is None (the default face of 002984's spawned body)
constexpr size_t BioPawn_MorphHead = 0x0864;
static_assert(BioPawn_MorphHead == BioPawn_HeadMesh + 8 && BioPawn_HairMesh == BioPawn_MorphHead + 8, "SDK LE2 ABioPawn.MorphHead");
// v0.21.121 (me2-qa 002994: the body had a bare head while our Shepard wore its breather helmet): ASFXPawn_Player fields that
// CopyPawnAppearance leaves out. OverrideHelmetID (transient; ForceShowHelmet/ForceHideHelmet set it, UpdateBodyAppearance uses it
// before HelmetID when >= 0) and bUseCasualAppearance (bit 0x1 of the dword at 0xDB0). SFXGame_classes.h LE2.
constexpr size_t PlayerPawn_HelmetID = 0x0D98, PlayerPawn_OverrideHelmetID = 0x0D9C, PlayerPawn_FlagsDB0 = 0x0DB0;
constexpr uint32_t PlayerPawn_bUseCasualAppearance = 0x00000001;
static_assert(PlayerPawn_OverrideHelmetID == PlayerPawn_HelmetID + 4 && PlayerPawn_FlagsDB0 == 0x0DB0, "SDK LE2 ASFXPawn_Player helmet");
// v0.21.122 (the host body): the outfit block CasualID..OverrideHelmetID (13 ints) and CombatAppearance, compared to redress the body
constexpr size_t PlayerPawn_CasualID = 0x0D6C, PlayerPawn_CombatAppearance = 0x0DB4;
static_assert(PlayerPawn_HelmetID == PlayerPawn_CasualID + 11 * 4 && PlayerPawn_CombatAppearance == PlayerPawn_FlagsDB0 + 4, "SDK LE2 ASFXPawn_Player outfit IDs");

#pragma pack(pop)

} // namespace Sdk
} // namespace ME3Coop
