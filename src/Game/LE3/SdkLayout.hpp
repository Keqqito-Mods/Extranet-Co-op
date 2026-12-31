#pragma once
// Every engine offset, bitmask and UFunction parameter layout the mod uses, in one place.
//
// Source of truth: extern/LExSDK/LE3 (TheFeckless generator, MELE fork) for
// MassEffect3.exe 2.0.0.48602. Each value below was checked against those headers.
// If BioWare ever patches LE3, regenerate the SDK and update this file; GameVersion.cpp
// refuses to install hooks on an unknown executable version.
//
// Parameter structs are declared under #pragma pack(4) exactly like the SDK
// (e.g. GetMapName's FString return lives at +0x04, not +0x08), and static_asserts pin
// every offset we rely on.

#include <cstddef>
#include <cstdint>

namespace ME3Coop {
namespace Sdk {

// --- Global RVAs (SdkInitializer.h) -----------------------------------------------
constexpr uintptr_t RVA_GNames   = 0x17B33D0;
constexpr uintptr_t RVA_FNameFromText = 0x8B6B0;   // v0.21.276: FName::FName(const wchar_t*, EFindName, split the number)
constexpr uintptr_t RVA_GObjects = 0x1887E40;
constexpr int VTable_ProcessEvent = 70;            // virtual offset 0x230

// --- Core.Object / Field -----------------------------------------------------------
constexpr size_t Object_Index           = 0x0008;  // int ObjectInternalInteger: this object's slot in GObjects (v0.18.0, SDK LE3 Core_classes.h)
constexpr size_t Object_ObjectFlags     = 0x000C;  // uint64
static_assert(Object_Index + 4 == Object_ObjectFlags, "ObjectInternalInteger sits right before ObjectFlags");
constexpr size_t Object_Outer           = 0x0040;
constexpr size_t Object_Name            = 0x0048;
constexpr size_t Object_Class           = 0x0050;
constexpr size_t Object_ObjectArchetype = 0x0058;
constexpr size_t Field_SuperField       = 0x0060;  // UClass -> parent UClass
constexpr size_t Field_Next             = 0x0068;  // UField* (Core_classes.h UField; v0.18.4: property lookup)
constexpr size_t Struct_Children        = 0x0070;  // UField* first child (Core_classes.h UStruct)
// Core.Function (Core_classes.h, NOT AUTO-GENERATED members of UFunction)
constexpr size_t Function_FunctionFlags = 0x00E0;  // DWORD
constexpr size_t Function_iNative       = 0x00E4;  // short: native opcode index, 0 if none
constexpr uint64_t RF_PendingKill       = 0x0000000020000000ull;  // UE3 UnObjBas.h

// --- Engine.Actor -----------------------------------------------------------------
constexpr size_t Actor_Modules      = 0x0070;      // TArray<USFXModule*>
constexpr size_t Actor_GeneratedEvents = 0x00E0;   // TArray<USequenceEvent*> (events attached to this actor)
constexpr size_t Actor_Location     = 0x0108;
constexpr size_t Actor_Rotation     = 0x0114;
constexpr size_t Actor_RotationRate = 0x0174;      // FRotator (Engine_classes.h AActor; v0.7.1 possessed squadmate turn speed)
constexpr size_t Vehicle_Driver = 0x05B4;            // APawn* (Engine_classes.h AVehicle; v0.18.79 vehicle watch)
constexpr size_t Pawn_DesiredRotation = 0x0344;     // FRotator (Engine_classes.h APawn; v0.8.1 yaw follow)
// v0.21.269: Engine_classes.h AController.FocalPosition 0x02D8 (Engine_structs.h FBasedPosition: Position first, Base at +0x30), Focus 0x03E4
constexpr size_t Controller_FocalPosition = 0x02D8;
constexpr size_t Controller_FocalBase = 0x0308;      // AActor*
constexpr size_t Controller_Focus = 0x03E4;          // AActor*
static_assert(Controller_FocalBase == Controller_FocalPosition + 0x30, "FBasedPosition.Base");
constexpr size_t BioPawn_CoverType = 0x0E26;        // byte ECoverType, 0 = not in cover (v0.8.1)
constexpr size_t BioPawn_CoverAction = 0x0E27;      // byte ECoverAction (v0.10.0): 3/4 lean, 5 pop-up
constexpr uint8_t CoverType_Standing = 1, CoverType_MidLevel = 2;
constexpr uint8_t CoverAction_Default = 0, CoverAction_LeanRight = 4, CoverAction_PopUp = 5;
// v0.21.210: Engine_classes.h ECoverAction, ECoverDirection as BioPawn.SetCoverDirection gets it (SFXGame.txt 149564: 1 left, 2 right)
constexpr uint8_t CoverAction_BlindLeft = 1, CoverAction_BlindRight = 2, CoverAction_LeanLeft = 3, CoverAction_BlindUp = 6,
                  CoverAction_PeekLeft = 7, CoverAction_PeekRight = 8, CoverAction_PeekUp = 9, CoverAction_Aimback = 11;   // 11: v0.21.213
// v0.10.2 (Cowork F7: CoverType/CoverAction alone don't pose a copy): what the coverinfo probe compares.
// SFXGame_classes.h ABioPawn: CurrentLink (Net), CurrentSlotIdx (Net), CoverDirection (Net), and the
// flags word with bWasInCover (0x200) / bIsInStationaryCover (0x400). Engine_classes.h
// USkeletalMeshComponent.AnimTickArray (every node of the tree, FAnimTickEntry 0x14 bytes:
// Node, TotalWeight); node names and active children use AnimNode_NodeName / AnimBlendList_ActiveChildIndex below.
constexpr size_t BioPawn_CurrentLink = 0x0B68;      // ACoverLink*
constexpr size_t BioPawn_CurrentSlotIdx = 0x0CC4;   // int
constexpr size_t BioPawn_CoverFlags = 0x0E1C;
constexpr uint32_t BioPawn_bWasInCover = 0x200, BioPawn_bIsInStationaryCover = 0x400;
constexpr size_t BioPawn_CoverDirection = 0x0E25;   // byte
// v0.10.3 (Cowork G2a/G2b, D6): real cover = a CoverLink slot. Engine_classes.h AWorldInfo.CoverList (linked
// through ACoverLink.NextCoverLink) and ACoverLink.Slots (TArray<FCoverSlot>, positions via GetSlotLocation).
constexpr size_t WorldInfo_CoverList = 0x06D0;      // ACoverLink*
constexpr size_t CoverLink_Slots = 0x0374;          // TArray<FCoverSlot>
constexpr size_t CoverLink_NextCoverLink = 0x03D4;  // ACoverLink*
// v0.21.208: Engine_structs.h FCoverSlot, 0xE3 long, 0xE4 apart (pointers are aligned to 4 in this engine): CoverType (byte ECoverType) at 0xE1
constexpr size_t CoverSlot_Stride = 0xE4, CoverSlot_CoverType = 0xE1;
static_assert(CoverSlot_CoverType < CoverSlot_Stride, "FCoverSlot: CoverType inside the slot");
constexpr size_t SkelComp_AnimTickArray = 0x0278;   // TArray<FAnimTickEntry>
constexpr size_t AnimTickEntry_Stride = 0x14, AnimTickEntry_TotalWeight = 0x08;
static_assert(BioPawn_CoverDirection + 1 == BioPawn_CoverType && BioPawn_CoverType + 1 == BioPawn_CoverAction, "cover bytes");
// v0.10.0 item 6.6: head look-at. Actor.Modules (Engine_classes.h AActor) holds an SFXModule_LookAt on
// characters (SFXGame_classes.h USFXModule_LookAt): m_pTarget, and the flags word with
// bEnableLookAtTargeting (0x4) and bAutoLookAtPlayer (0x8).
constexpr size_t LookAtModule_Controllers = 0x0070; // TArray<BioActorLookAtController*>
constexpr size_t LookAtModule_Target = 0x0080;     // Actor* m_pTarget
constexpr size_t LookAtModule_Flags = 0x00B4;
constexpr uint32_t LookAt_bEnableTargeting = 0x4, LookAt_bAutoLookAtPlayer = 0x8;
constexpr size_t Actor_Velocity     = 0x0138;
constexpr size_t Actor_Acceleration = 0x0144;
constexpr size_t Actor_WorldInfo    = 0x0198;
constexpr size_t Actor_Tag          = 0x01A0;      // FName (v0.3.3 wrongly used 0x0068)
constexpr size_t Actor_Flags25C     = 0x025C;
constexpr uint32_t Actor_bStatic         = 0x00000001;
constexpr uint32_t Actor_bHidden         = 0x00000002;
constexpr uint32_t Actor_bNoDelete       = 0x00000004;
constexpr uint32_t Actor_bDeleteMe       = 0x00000008;
constexpr size_t Actor_Flags260     = 0x0260;
constexpr uint32_t Actor_bMovable        = 0x00080000;   // in Flags260
constexpr uint32_t Actor_bPendingDelete  = 0x00800000;   // in Flags260
constexpr uint32_t Actor_bCanBeDamaged   = 0x00200000;   // v0.18.89: in Flags260 (Engine_classes.h AActor 0x0260 [0x00200000])
constexpr uint32_t Actor_bCollideActors  = 0x20000000;
constexpr uint32_t Actor_bCollideWorld   = 0x40000000;   // v0.18.21 (S1): in Flags260 (Engine_classes.h AActor 0x0260 [0x40000000])
constexpr uint8_t PHYS_None = 0;
constexpr size_t Actor_Physics      = 0x0268;      // EPhysics byte (1 = PHYS_Walking, 2 = PHYS_Falling)
// v0.21.72: float Actor.m_fGravityScaling (Engine_classes.h AActor 0x0244). SFXAI_Henchman.ResetToIdle sets it to 0 and only the
// henchman AI's SFXAICmd_ResetHenchman puts it back to 1 (lexdump/SFXGame.txt #14552); a squadmate we possess runs no AI command.
constexpr size_t Actor_GravityScaling = 0x0244;
static_assert(Actor_GravityScaling < Actor_Physics, "AActor: m_fGravityScaling before Physics");
constexpr uint8_t Physics_RigidBody = 10;           // EPhysics PHYS_RigidBody (ragdoll; v0.7.0 item 20)
constexpr size_t Actor_Flags264     = 0x0264;
constexpr uint32_t Actor_bBlockActors    = 0x00000001;
constexpr uint32_t Actor_bJustTeleported = 0x00000800;

// --- Engine.Pawn / SFXGame.BioPawn ------------------------------------------------
constexpr size_t Pawn_Controller    = 0x0374;
constexpr size_t Pawn_NextPawn      = 0x037C;
constexpr size_t Pawn_Mesh          = 0x03F4;
// v0.21.83 (15 Dec people session: players' squadmates drawn 4-5 ft up on the host): Engine_classes.h APawn.CylinderComponent 0x3FC,
// UPrimitiveComponent.Translation 0x1E0 (FVector), UCylinderComponent.CollisionHeight 0x224
constexpr size_t Pawn_CylinderComponent = 0x03FC;
constexpr size_t Primitive_Translation  = 0x01E0;
constexpr size_t Cylinder_CollisionHeight = 0x0224;
constexpr size_t Cylinder_CollisionRadius = 0x0228;   // v0.21.144: UCylinderComponent.CollisionRadius (Engine_classes.h)
static_assert(Cylinder_CollisionRadius == Cylinder_CollisionHeight + 4, "UCylinderComponent: CollisionHeight then CollisionRadius");
// v0.21.85 (me3-qa 003073, note 3 'floating'): BioPawn.MeshTranslationOffset / DesiredMeshTranslationOffset (FVector, transient;
// SFXGame_classes.h ABioPawn 0x0A54 / 0x0A60), the native mesh offset (SetMeshTranslationOffset, SFXGame.txt #12155)
constexpr size_t BioPawn_MeshTranslationOffset = 0x0A54;
constexpr size_t BioPawn_DesiredMeshTranslationOffset = 0x0A60;
static_assert(BioPawn_DesiredMeshTranslationOffset == BioPawn_MeshTranslationOffset + 0xC, "BioPawn: the two mesh offsets");
// v0.21.87 (probe downcopy's hold): SFXAI_Core.m_bCanResurrect (SFXGame_classes.h ASFXAI_Core 0x0828, bit 0x00400000; default True).
// SFXAICmd_Fallen (SFXGame.txt #23269) waits only while IsInCombat() and then resurrects a downed henchman, unless this is off.
constexpr size_t SFXAICore_Flags828 = 0x0828;
constexpr uint32_t SFXAICore_bCanResurrect = 0x00400000;
static_assert(Pawn_CylinderComponent == Pawn_Mesh + 8, "APawn: Mesh then CylinderComponent");
constexpr size_t Pawn_InvManager    = 0x0414;      // AInventoryManager*
// v0.21.123 (003496): AController* LastHitBy (Engine_classes.h APawn 0x040C); SFXModule_Damage.ProcessHit sets it to the
// instigator when a hit lands on a pawn that lives on (SFXGame.txt #10761)
constexpr size_t Pawn_LastHitBy     = 0x040C;
static_assert(Pawn_LastHitBy + 8 == Pawn_InvManager, "APawn LastHitBy sits 8 bytes before InvManager");
// v0.18.110 (user decision D1, 10 Nov: a client's heavy-weapon pickup goes to its own squadmate): SFXGame_classes.h
// ASFXWeaponFactory.WeaponClass (UClass*); SFXWeaponFactory.Used (SFXGame.txt #48013) spawns it for an SFXPawn_Player only
constexpr size_t WeaponFactory_WeaponClass = 0x03AC;
// v0.21.4 (people session 13 Nov A2: the flamethrower pickup came back while Player 3 held one): ASFXWeaponFactory.LastWeaponPickedUp
// (ASFXWeapon*): SFXWeaponFactory.DelayRespawn (SFXGame.txt #47995) holds the respawn while it is a heavy weapon with ammo
constexpr size_t WeaponFactory_LastWeaponPickedUp = 0x03B4;
static_assert(WeaponFactory_LastWeaponPickedUp == WeaponFactory_WeaponClass + 8, "SFXGame_classes.h ASFXWeaponFactory");
constexpr size_t Pawn_Weapon        = 0x041C;      // AWeapon* (the weapon in hand)
constexpr size_t WeaponReticle_Weapon = 0x0098;    // v0.18.9 (22c C1): SFXGUI_WeaponReticleBase.m_oWeapon (its impact subscription)
constexpr size_t Pawn_DrivenVehicle = 0x0404;      // AVehicle* (v0.8.1: skip pawns in a vehicle)
// v0.7.0 shot replication (Engine_classes.h APawn): what UE3 replicates for a remote shooter.
constexpr size_t Pawn_FlashLocation = 0x0350;      // FVector, last hit location (RepNotify)
constexpr size_t Pawn_ShotCount     = 0x0564;      // int, ++ per shot (SFXWeapon.WeaponFired)
constexpr size_t Pawn_FlashCount    = 0x0582;      // byte (RepNotify)
// v0.7.0 aiming (SFXGame_classes.h ASFXWeapon_NativeBase): set by SFXWeapon.SetZoomed (tight aim).
constexpr size_t SFXWeapon_Flags3BC = 0x03BC;
// v0.18.44 (000557): SFXGame_classes.h ASFXWeapon bSuppressDamage (0x10B4, bit 0x20): ProcessInstantHit_Internal skips its
// TakeDamage (impact effects still play). A replayed shot (FlashLocationUpdated with bViaReplication) reaches it through
// CalcRemoteImpactEffects -> ProcessInstantHit, and in a standalone game that hit is authoritative.
constexpr size_t SFXWeapon_Flags10B4 = 0x10B4;
constexpr size_t Weapon_Mesh = 0x0380;                     // v0.21.230: UMeshComponent* (Engine_classes.h AWeapon)
static_assert(Weapon_Mesh < 0x3BC, "AWeapon.Mesh lies before SFXWeapon_NativeBase's fields");
constexpr uint32_t SFXWeapon_bSuppressDamage = 0x00000020;
constexpr uint32_t SFXWeapon_bSuppressCameraShake = 0x00000040;   // v0.18.48: SFXGame_classes.h 27273, read by PlayFireEffects
static_assert(SFXWeapon_Flags10B4 > SFXWeapon_Flags3BC, "SFXWeapon's own flags follow SFXWeapon_NativeBase's");
constexpr uint32_t SFXWeapon_bIsZoomed = 0x00000080;
// v0.21.214 (E4416-1): the magazine and the held triggers of a copy's own weapon (SFXGame_classes.h 19604, 27311; Engine_classes.h 5450)
constexpr size_t Weapon_CurrentFireMode = 0x03B0;      // byte (Engine_classes.h 5341)
constexpr size_t SFXWeapon_AmmoUsedCount = 0x03B8;     // int
constexpr uint32_t SFXWeapon_bWeaponCanBeReloaded = 0x00002000;   // v0.21.215, in Flags10B4: SFXGame_classes.h 27280, read by CanReload only
constexpr size_t SFXWeapon_DefaultFireMode = 0x10BE;   // byte EFireMode: 1 semi-auto, 2 full auto, 3 burst (0 is none of a gun's own)
constexpr size_t InventoryManager_PendingFire = 0x0270;   // TArray<int>, one per fire mode: data, then the count at +8
static_assert(SFXWeapon_AmmoUsedCount + 4 == SFXWeapon_Flags3BC, "ASFXWeapon_NativeBase AmmoUsedCount sits before its flags");
static_assert(SFXWeapon_DefaultFireMode > SFXWeapon_Flags10B4, "ASFXWeapon DefaultFireMode follows its flags");
// v0.21.11 (people session 13 Nov A3: one client saw no flame from another client's flamethrower): SFXGame_classes.h ASFXWeapon
// PSC_MuzFlashEmitter (0x0D78). On SFXWeapon_Heavy_Beam_Base (the flamethrower: its MuzFlashPSC0 template is
// BioVFX_C_FlameThrower.Particles.Flame_Thrower_Player, ME3 dump SFXWeapon_Heavy_Flamethrower_Player.txt #1237) it is the
// flame or beam itself, whose end is the emitter's 'Impact'/'Impact_lag' vector parameters.
constexpr size_t SFXWeapon_PSC_MuzFlashEmitter = 0x0D78;
static_assert(SFXWeapon_PSC_MuzFlashEmitter > SFXWeapon_Flags3BC && SFXWeapon_PSC_MuzFlashEmitter < SFXWeapon_Flags10B4, "ASFXWeapon's own fields");
constexpr size_t Pawn_Flags574      = 0x0574;
constexpr size_t Pawn_Flags578      = 0x0578;
constexpr uint32_t Pawn_bCanPickupInventory = 0x00000040;   // v0.13.0 (stage 9 §7): henchmen have it off; thermal clips need it
// v0.18.6 (WORKLIST_2026-10-21 T6/T7.7): Engine_classes.h APawn traversal abilities (0x574 / 0x578 bit fields)
constexpr uint32_t Pawn_bCanMantle = 0x40000000, Pawn_bCanClimbUp = 0x80000000;                         // at 0x574
constexpr uint32_t Pawn_bCanSwatTurn = 0x00000002, Pawn_bCanLeap = 0x00000004, Pawn_bCanCoverSlip = 0x00000008;   // at 0x578
static_assert(Pawn_Flags574 + 4 == Pawn_Flags578, "the two traversal flag words are adjacent");
// v0.21.60 (me3-qa 002393): Engine_classes.h APawn m_bEnableRagdollRecovery. BioPawn.OnEnterRagdoll (SFXGame #11452) enters the
// state InRagdoll, which stands the pawn up after 1 s (#11474 -> RagdollRecovery), only while it is on.
constexpr uint32_t Pawn_bEnableRagdollRecovery = 0x80000000;   // at 0x578
constexpr uint32_t Pawn_bDesiredRotationSet = 0x10000000, Pawn_bLockDesiredRotation = 0x20000000;   // v0.21.271: at 0x578 (Engine_classes.h:20658)
constexpr uint32_t Pawn_bNoWeaponFiring = 0x00010000;
// v0.18.87 (QA 000909: a host cast replayed right after the copy left cover ended at once): Engine_classes.h APawn bit fields at 0x574
constexpr uint32_t Pawn_bWantsToCrouch = 0x00000020, Pawn_bIsCrouched = 0x00000040;   // at 0x574
constexpr uint32_t Pawn_bIsFemale = 0x00000020;   // v0.18.10 (B1): at 0x578 (Engine_classes.h APawn); Tech Armor's female shell
// v0.17.0 (P6, hotbar): BioPlayerController.m_aHotKeyDefines[8] (FSFXHotKeyDefinition {nmPawn, nmPower}, 0x10 each),
// USFXSFHandler_PowerWheel.m_aPowerIcons (TArray<USFXGUIValue_PowerIcon*>), USFXGUIValue_PowerIcon pPawn / nmPowerName.
constexpr size_t BioPC_HotKeyDefines = 0x092C;
constexpr size_t PowerWheel_PowerIcons = 0x045C;
constexpr size_t PowerIcon_Pawn = 0x019C;
constexpr size_t PowerIcon_PowerName = 0x01A4;
// v0.17.0 (P4.4): ASFXInventoryManager weapon lights (SEQ_FLASHLIGHT_HANDLER -> AddWeaponDynamicLights on "(player)").
constexpr size_t InvManager_AttachedFlashlight = 0x02FC;     // ALight*
constexpr size_t InvManager_AttachedAmbientLight = 0x0304;   // ALight*
constexpr size_t InvManager_Flags3A4 = 0x03A4;
constexpr uint32_t InvManager_bFlashlightAttached = 0x00000002;
constexpr size_t Actor_Base = 0x0188;                       // v0.17.0 (P2.5): AActor* Base (SeqAct_AttachToActor sets it)
constexpr uint8_t PHYS_Walking = 1;
constexpr uint8_t PHYS_Falling = 2;       // v0.17.0 (P2.7): Engine_classes.h APawn 0x578 bit 0x10000
constexpr uint8_t PHYS_Flying = 4, PHYS_Interpolating = 7;   // v0.18.8b (22c M1): EPhysics (Engine_classes.h)
constexpr uint8_t kPhysLadder = 9;   // v0.18.24 (S11.1): EPhysics PHYS_Ladder (Engine_classes.h)
// v0.18.8b (22c S2): Camera.ViewTarget.Target (FTViewTarget at 0x3D8, Target at +0x1C), FadeAmount, AnimCameraActor
constexpr size_t Camera_ViewTargetActor = 0x03D8 + 0x001C;
constexpr size_t Camera_AnimCameraActor = 0x04C8;
constexpr size_t Camera_FadeAmount = 0x04E4;
// v0.18.32 (WORKLIST_2026-10-28b E1): the rest of Camera's fade (Engine_classes.h ACamera). UpdateCamera moves FadeAmount
// only while bEnableFading and FadeTimeRemaining > 0 and FadeTime > 0; the HUD's alpha reads FadeAmount either way.
constexpr size_t Camera_FadeAlpha = 0x04B8;                 // FVector2D (from, to)
constexpr size_t Camera_FadeTime = 0x04FC;
constexpr size_t Camera_FadeTimeRemaining = 0x0500;
constexpr size_t Camera_Flags504 = 0x0504;
constexpr uint32_t Camera_bEnableFading = 0x00000004;
static_assert(Camera_FadeTime + 4 == Camera_FadeTimeRemaining && Camera_FadeTimeRemaining + 4 == Camera_Flags504, "Camera fade fields");
constexpr uint32_t Pawn_bIsWalking  = 0x00000010;
constexpr size_t BioPawn_fMoveMag   = 0x0C64;
constexpr size_t BioPawn_AnimMoveSpeedSnapshot = 0x0DAC;
constexpr size_t BioPawn_PowerManager = 0x0C18;    // USFXPowerManager*
// v0.18.8 (C9 probe): UTexture.Resource (FTextureResource*), UTexture2D.SizeX/SizeY (SDK Engine_classes.h)
constexpr size_t Texture_Resource = 0x0060;
constexpr size_t Texture2D_SizeX = 0x0120, Texture2D_SizeY = 0x0124;
// v0.18.8 (R1, T7.4): SFXModule_DamagePlayer's bleed-out screen (SDK SFXGame_classes.h; the class default holds the
// shared assets: CE_BleedOut = BioVFX_FB_PlayerDamage.VCFX.GameOver_Screen_VCFX, MIC_Bleedout = ...Inst_GameOverBlood)
constexpr size_t DamagePlayer_BleedoutVFXCurve = 0x0234;          // FInterpCurveFloat (TArray<FInterpCurvePointFloat> + mode)
constexpr size_t DamagePlayer_CE_BleedOut = 0x027C;                // URvrClientEffectInterface*
constexpr size_t DamagePlayer_MIC_Bleedout = 0x0284;               // UMaterialInstanceConstant*
constexpr size_t DamagePlayer_BleedoutStartThreshold = 0x02AC;     // float (0.25)
constexpr size_t DamagePlayer_InitialBleedoutPct = 0x02B0;         // float
constexpr size_t DamagePlayer_BleedoutVFXInterpSpeed = 0x02B4;     // float
constexpr size_t InterpCurvePointFloat_Stride = 0x0014;           // InVal, OutVal, ArriveTangent, LeaveTangent, InterpMode
static_assert(DamagePlayer_MIC_Bleedout == DamagePlayer_CE_BleedOut + 8, "SFXModule_DamagePlayer layout");
static_assert(DamagePlayer_BleedoutVFXInterpSpeed == DamagePlayer_InitialBleedoutPct + 4, "SFXModule_DamagePlayer layout");
constexpr size_t BioPawn_FlagsE1C   = 0x0E1C;
constexpr uint32_t BioPawn_bMin1Health = 0x02000000; // health cannot drop below 1 (client enemy puppets)
// v0.21.114 (me3-qa 003337): BioPawn.ModifyDamage (SFXGame.txt #11369) refuses all damage while InGodMode(), m_bPlotProtected,
// !bCanBeDamaged or the pawn's PhysicsVolume.bNeutralZone
constexpr uint32_t BioPawn_bPlotProtected = 0x08000000;   // in FlagsE1C (SFXGame_classes.h ABioPawn 0x0E1C [0x08000000])
constexpr size_t Actor_PhysicsVolume = 0x01C8;           // APhysicsVolume* (Engine_classes.h AActor 0x01C8)
constexpr size_t PhysicsVolume_Flags300 = 0x0300;
constexpr uint32_t PhysicsVolume_bNeutralZone = 0x00000200;   // Engine_classes.h APhysicsVolume 0x0300 [0x00000200]
constexpr size_t Controller_Flags47C = 0x047C;
constexpr uint32_t Controller_bGodMode = 0x00000002;     // Engine_classes.h AController 0x047C [0x00000002]
constexpr size_t BioPawn_FlagsE20   = 0x0E20;
constexpr uint32_t BioPawn_bIsDead  = 0x00000200;
constexpr uint32_t BioPawn_bIsDowned = 0x00000100;   // SFXGame_classes.h ABioPawn.bIsDowned (MP downed state)
// v0.4.7: game modes (SFXGame_classes.h ABioPlayerController.GameModeManager2, USFXGameModeManager.CurrentMode)
constexpr size_t BioPC_GameModeManager2 = 0x0C38;
constexpr size_t BioPC_PlayerSelection = 0x0C50;      // UBioPlayerSelection* (v0.6.0 ping target)
constexpr size_t PlayerSelection_CurrentTarget = 0x0070;   // AActor* m_oCurrentSelectionTarget
constexpr size_t BioPC_KismetNoSaveReason = 0x0CF8;   // int strref shown by CanSave (v0.6.0)
constexpr size_t BioPC_Flags_DA0 = 0x0DA0;
constexpr uint32_t BioPC_bKismetNoSave = 0x00200000;   // CanSave() refuses first thing when set
constexpr size_t GameModeManager_GameModes = 0x0070;     // v0.11.1: TArray<USFXGameModeBase*>, indexed by EGameModes
constexpr size_t GameModeBase_Bindings = 0x00A8;         // v0.11.1: USFXGameModeBase.Bindings, TArray<FKeyBind> (the live key bindings)
// Engine_structs.h FKeyBind (0x1C; 8-aligned, so 0x20 apart in arrays): Command FString, Name FName, Control/Shift/Alt bits.
constexpr size_t KeyBind_Command = 0x00, KeyBind_Name = 0x10, KeyBind_Flags = 0x18, KeyBind_Stride = 0x20;
constexpr size_t KeyBind_PackedStride = 0x1C;            // the SDK's struct size: what LE3's Bindings arrays use (two-PC run K2); the reader still checks
constexpr uint32_t KeyBind_bControl = 0x1, KeyBind_bShift = 0x2, KeyBind_bAlt = 0x4;
constexpr size_t GameModeManager_CurrentMode = 0x00A8;   // EGameModes: 0 Default, 3 PowerWheel, 4 WeaponWheel, 5 Command, 7 Conversation, 8 Cinematic, 9 GUI
constexpr int kGameModeConversation = 7;                 // v0.18.2 (SFXGame_classes.h EGameModes)
constexpr int kGameModeCinematic = 8;
constexpr int kGameModeGUI = 9;
// v0.21.83 (15 Dec people session, Sur'Kesh): GameMode_Movie. Script turns it on only in BioSeqAct_MovieBink.Activated and off in its
// Deactivated (SFXGame.txt #17464/#17467; SFXGUI_SplashScreen.Initialize also turns it off); the native loading movie uses the
// specifier 'LoadingMovie' (SFXGameModeMovie.ActivateSpecifier, #28776). SFXGame_classes.h USFXGameModeBase.bIsActive (0xD0 bit 2),
// USFXGameModeMovie.bLoadingMovie (0xD8 bit 1), USFXEngine.LoadMovieManager (0xD98).
constexpr int kGameModeMovie = 10;
constexpr size_t GameModeBase_Flags = 0x00D0;
constexpr uint32_t GameModeBase_bIsActive = 0x00000002;
constexpr size_t GameModeMovie_Flags = 0x00D8;
constexpr uint32_t GameModeMovie_bLoadingMovie = 0x00000001;
constexpr size_t SFXEngine_LoadMovieManager = 0x0D98;
static_assert(GameModeBase_Flags == GameModeBase_Bindings + 0x28, "SFXGame_classes.h USFXGameModeBase: Bindings 0xA8 (0x10) ... flags 0xD0");

// --- SFXGame.SFXPowerManager / SFXPowerCustomActionBase -----------------------------
constexpr size_t PowerManager_Powers = 0x0060;     // TArray<USFXPowerCustomActionBase*>
constexpr size_t PowerAction_PowerName = 0x046C;   // FName
// v0.5.0 medi-gel revive (SFXGame_classes.h USFXPowerCustomActionBase / UBioCustomAction / ABioPawn)
constexpr size_t PowerAction_PowerCustomActionID = 0x0484;  // int
constexpr size_t PowerAction_Rank = 0x0488;                // float, < 1 = not learned
// v0.10.0 (stage 6, rest of item 25): what SFXPowerLevelUpHelper.IncreaseRank / EvolvePower use.
constexpr size_t PowerAction_RankCosts = 0x03C4;            // TArray<int>: cost of the next rank, by current rank
constexpr size_t PowerManager_EvolveRank = 0x00F4;          // int (config, 4): ranks from here pick an evolution
constexpr size_t PlayerParty_PowerUnlockRequirements = 0x0FF8;   // TArray<FPowerUnlockRequirement> (ASFXPawn_PlayerParty)
constexpr size_t PlayerParty_CharacterLevel = 0x1048;      // int
constexpr size_t PowerUnlock_Stride = 0x18;                 // {RequiredPowerClass, PowerClass +8, Rank +0x10, RequiredLevel +0x14}
constexpr size_t PowerAction_CurrentCooldownTime = 0x0498;  // float, > 0 while cooling down
// v0.18.53 (3 Nov session D6): SFXGame_classes.h USFXPowerCustomActionBase CooldownTime 0x0110 / HenchmanCooldownTime 0x0144, both
// FPowerData (0x34: DynamicBonuses TArray 0x00, RankBonuses[6] 0x10, BaseValue 0x28, CurrentValue 0x2C, Formula 0x30;
// SFXGame_structs.h FPowerData). GetPowerCooldown returns HenchmanCooldownTime.CurrentValue for an SFXPawn_Henchman.
constexpr size_t PowerAction_CooldownTime = 0x0110;
constexpr size_t PowerAction_HenchmanCooldownTime = 0x0144;
constexpr size_t PowerData_RankBonuses = 0x10, PowerData_BaseValue = 0x28, PowerData_CurrentValue = 0x2C, PowerData_Formula = 0x30;
static_assert(PowerAction_HenchmanCooldownTime == PowerAction_CooldownTime + 0x34, "FPowerData is 0x34 bytes");
constexpr size_t PowerAction_bEnabledFlags = 0x04DC;        // bEnabled = bit 0
// v0.18.12 (WORKLIST_2026-10-23c G3): SFXGame_classes.h USFXPowerCustomActionBase 0x04DC [0x00000008] m_bPlayerOrderedPowerUse
// (transient). SFXPowerCustomAction_DefensiveShield.CanUsePower (Barrier, Tech Armor, Fortification, ...) refuses a henchman's
// cast without it unless the profile's squad power option is on; ChoosePowerTarget sets it from its bPlayerOrdered argument
constexpr uint32_t PowerAction_bPlayerOrderedPowerUse = 0x08;
constexpr size_t CustomAction_LastFinishedTime = 0x00E0;    // float (WorldInfo time the action last finished)
constexpr size_t BioPawn_CurrentCustomAction = 0x0C20;      // int
constexpr int BioPawn_CustomActionReload = 9;     // BioPawn.ReloadWeapon() = StartCustomAction(9) (v0.7.0)
// v0.8.0: a power runs as StartCustomAction(132, None, bForced, <power index>) (BioPawn.StartPowerCustomAction),
// so CurrentCustomAction is 132 for every power and the power is CurrentPowerCustomAction (an index into
// PowerCustomActions = the power's PowerCustomActionID).
constexpr int BioPawn_CustomActionPower = 132;
constexpr size_t BioPawn_CurrentPowerCustomAction = 0x0C28;   // int
constexpr size_t BioPawn_SyncPawn = 0x0B00;                     // APawn* (sync melee / grab partner; v0.8.0 item 27)
constexpr size_t BioPawn_CustomActionClasses = 0x069C;          // TArray<UClass*>, indexed by custom action id (v0.8.1)
// v0.18.4 D1 (PowerCastFx; WORKLIST_2026-10-20b): other players' casts as multiplayer's remote pawns play them.
// Engine_classes.h AActor; Core_classes.h ENetRole (None 0, SimulatedProxy 1, AutonomousProxy 2, Authority 3).
// A ROLE_SimulatedProxy caster gets no real projectile (ReleaseProjectilePower) and no impacts (OnPowerDetonated
// applies them only for ROLE_Authority); its animation, caster/release/detonation effects still play.
constexpr size_t Actor_RemoteRole = 0x0269;                     // uint8
constexpr size_t Actor_Role = 0x026A;                           // uint8
constexpr uint8_t kRoleSimulatedProxy = 1;
constexpr uint8_t kRoleAuthority = 3;
// v0.18.90 (6 Nov session report 11: the Grunt mission's webs and rachni eggs): SFXGame_classes.h ASFXPlaceableBase bitfield
// 0x0314 (bIsDeactivated 0x1, bIsDestroyed 0x2). PlaceableDestroyed sets it; SFXPlaceable_Generic's (webs) hides the mesh and
// turns collision off (SetDestroyed), SFXPlaceable_RachniEgg's swaps the mesh, blasts and, for ROLE_Authority only, does its
// area damage and may spawn a swarmer.
constexpr size_t PlaceableBase_Flags314 = 0x0314;              // uint32 bitfield
constexpr uint32_t PlaceableBase_bIsDestroyed = 0x2;
// v0.18.27 (PowerPets): drones, turrets and decoys are SFXPawns with bIsPet whose Instigator is the caster (the powers'
// Spawn* functions set it). Engine_classes.h AActor.Instigator; SFXGame_classes.h ASFXPawn bitfield 0x0FF4, bIsPet 0x40000.
constexpr size_t Actor_Instigator = 0x0190;                     // APawn*
constexpr size_t SFXPawn_Flags0FF4 = 0x0FF4;                    // uint32 bitfield (bAllowHeadGib 0x1 ... bCanDropAmmo 0x80000)
constexpr uint32_t SFXPawn_bIsPet = 0x00040000;
static_assert(Actor_Instigator + 0x10 == 0x01A0, "Actor.Instigator sits 0x10 before Actor.Tag (0x1A0)");
constexpr int kCustomActionReactionStagger = 87;               // ECustomActionType CA_Reaction_Stagger (SFXGame_classes.h)
constexpr size_t BioPawn_PowerCustomActions = 0x06CC;           // TArray<UBioCustomAction*>, indexed by PowerCustomActionID
constexpr size_t BioPawn_PowerCustomActionClasses = 0x06BC;     // v0.18.10 (B4): TArray<UClass*> (an archetype's are its own powers)
static_assert(BioPawn_PowerCustomActionClasses + 0x10 == BioPawn_PowerCustomActions, "BioPawn power arrays");
constexpr size_t PowerAction_WheelDisplayIndex = 0x04CC;        // v0.18.10 (B4): int (SFXPowerCustomActionBase; LoadPowers sets it)
// v0.18.11 (WORKLIST_2026-10-23b F1): ABioPawn* (Transient). BioPawn.LoadCharacterClassData sets it just before
// InitializePowerList / LoadPawnPowers, so MyPawn == the pawn means the pawn's powers are set up.
constexpr size_t PowerManager_MyPawn = 0x00D0;
static_assert(PowerManager_MyPawn == PowerManager_Powers + 0x70, "SFXPowerManager: Powers 0x60, four delegate arrays, three delegates, MyPawn");
// FReplicatedCustomAction (SFXGame_structs.h; 0x24): BioCustomAction.Replicate fills it on the caster
constexpr size_t BioPawn_ReplicatedCustomActionInfo = 0x098C;
constexpr size_t RCA_Target = 0x0C, RCA_TriggerCounter = 0x14, RCA_CustomActionType = 0x18, RCA_PowerCustomActionType = 0x1C, RCA_Cmd = 0x20;
// USFXPowerCustomActionBase / USFXPowerCustomAction (SFXGame_classes.h)
constexpr size_t PowerAction_LocationToAimAt = 0x0454;          // FVector (transient): where the cast aims
constexpr size_t CustomAction_Pawn = 0x0098;                    // v0.18.38 (L2): BioCustomAction.m_oPawn (ABioPawn*)
constexpr size_t ZoneInfo_KillZ = 0x0278;                       // v0.18.38 (L2): AZoneInfo.KillZ (float; AWorldInfo derives from it)
constexpr size_t PowerAction_TargetToAimAt = 0x0474;            // AActor* (transient)
constexpr size_t PowerAction_PowerType = 0x04E0;                // uint8 EPowerType: 0 Instant, 1 Projectile, 2 Melee, 3 Buff (SDK LE3 enum)
constexpr uint8_t PowerType_Instant = 0;                        // v0.21.272: hits m_oTargetToAimAt only
constexpr uint8_t PowerType_Buff = 3;                           // v0.18.14 (K2): released on m_oTargetToAimAt only
constexpr size_t PowerAction_HenchmanPowerType = 0x04E1;        // uint8 (used when the caster is an SFXPawn_Henchman)
constexpr size_t PowerAction_ProjectileClass = 0x05B4;          // UClass*
constexpr size_t PowerAction_ReleaseTime = 0x06DC;              // float: seconds into the cast
constexpr size_t PowerAction_TimeSinceStart = 0x06E0;           // float
constexpr size_t PowerAction_Flags7B8 = 0x07B8;                 // bitfield
constexpr uint32_t PowerAction_bPowerStarted = 0x80, PowerAction_bPowerReleased = 0x100;
// v0.18.5 squad menu (WORKLIST_2026-10-20c; SFXGame_classes.h / SFXGame_structs.h, LE3)
// SFXPowerCustomActionBase: the text and rank track the game's squad screen shows (stringrefs)
constexpr size_t PowerAction_Ranks = 0x03B4;                    // TArray<FRankInfo2>
constexpr size_t RankInfo_Stride = 0x1C, RankInfo_Icon = 0x00, RankInfo_Name = 0x04, RankInfo_Description = 0x08,
                 RankInfo_Evolved1Name = 0x0C, RankInfo_Evolved1Description = 0x10, RankInfo_Evolved2Name = 0x14, RankInfo_Evolved2Description = 0x18;
constexpr size_t PowerAction_EvolvedChoices = 0x0424;           // int[6]: 0 none, 1/2 the evolution picked at that rank
constexpr size_t PowerAction_EvolvedRankCosts = 0x043C;         // int[6]
constexpr size_t PowerAction_IconResource = 0x047C;             // UGFxMovieInfo* (GUI_SF_PowerIcons.PowerIcons)
constexpr size_t PowerAction_DisplayName = 0x04A4;              // stringref
constexpr size_t PowerAction_Description = 0x04A8;
constexpr size_t PowerAction_DataDescription = 0x04AC;
constexpr size_t PowerAction_Icon = 0x04B4;                     // index into IconResource
constexpr size_t PowerAction_TalentDescription = 0x04B8;
// ASFXWeapon (class defaults): FScaledFloat {Bonuses TArray, X +0x10, Y +0x14, MaxLevel, Level, Value +0x20, StaticBonus}
constexpr size_t Weapon_Damage = 0x043C, Weapon_MagSize = 0x0464, Weapon_RateOfFire = 0x0554, Weapon_EncumbranceWeight = 0x0644;
constexpr size_t ScaledFloat_X = 0x10, ScaledFloat_Y = 0x14, ScaledFloat_Value = 0x20;
constexpr size_t Weapon_GUIImage = 0x0944;                      // FString: the store picture (Texture2D path)
constexpr size_t Weapon_AllowableWeaponMods = 0x09C4;           // TArray<FString>: mod class names
constexpr size_t Weapon_GUIClassName = 0x0FF4;                  // stringref ("Assault Rifle")
constexpr size_t Weapon_MaxWeaponMods = 0x105C;                 // int
// USFXWeaponMod (class defaults) / USFXModule_WeaponModManager
constexpr size_t WeaponMod_Level = 0x0120, WeaponMod_DisplayName = 0x0124, WeaponMod_Description = 0x0130, WeaponMod_Category = 0x0144;
constexpr size_t ModManager_WeaponMods = 0x0070;                // TArray<USFXWeaponMod*>: what the live weapon carries
// FHenchmanSaveRecord.WeaponMods: TArray<FWeaponModSaveRecord {TArray<FName> WeaponModClassNames, FName WeaponClassName}>
constexpr size_t HenchmanRecord_WeaponMods = 0x0020;
// v0.18.8 (C5): FHenchmanSaveRecord.Powers: TArray<FPowerSaveRecord {int EvolvedChoices[6]; FName PowerName, PowerClassName;
// float CurrentRank; int WheelDisplayIndex}> (SDK SFXGame_structs.h)
constexpr size_t HenchmanRecord_Powers = 0x0000;
constexpr size_t PowerRecord_Stride = 0x30, PowerRecord_Name = 0x18, PowerRecord_ClassName = 0x20, PowerRecord_Rank = 0x28;
static_assert(PowerRecord_Rank + 8 == PowerRecord_Stride, "FPowerSaveRecord layout");
constexpr size_t SFXEngine_PlayerWeaponMods = 0x0C20;            // TArray<FWeaponModSaveRecord> (Shepard's)
constexpr size_t WeaponModRecord_Stride = 0x18, WeaponModRecord_Names = 0x00, WeaponModRecord_WeaponClass = 0x10;

constexpr size_t BioPawn_Squad = 0x0BA8;                        // ABioBaseSquad* (v0.8.0 item 30)
constexpr size_t BioPawn_TalentPoints = 0x0C7C;                 // int, unspent (v0.8.0 item 25)
// v0.7.0 camera (SFXGame_classes.h ABioPawn): the third-person camera's hook (follow point) and arm.
// SFXPawn_Player.LoadCharacterClassData copies them from Shepard's character class; henchmen keep
// the BioPawn defaults (scale 1, offset 0). Read by the native SFXCameraMode.GetCameraHook.
constexpr size_t BioPawn_CameraHookOffset = 0x0AD8;   // FVector
constexpr size_t BioPawn_CameraArmOffset  = 0x0AE4;   // FVector
constexpr size_t BioPawn_CameraHookScale  = 0x0E10;   // float
constexpr size_t BioPawn_CameraArmScale   = 0x0E14;   // float
// v0.7.0 walkaround Shepard copy (SFXGame_classes.h ABioPawn / ASFXPawn_Player): what UpdateAppearance
// reads. CasualID 0x14DC .. OverrideHelmetID 0x1514 are 15 consecutive ints.
constexpr size_t BioPawn_HeadMesh = 0x0B38;                // USkeletalMeshComponent* (v0.13.0: Shepard copy face without a morph head)
constexpr size_t BioPawn_MorphHead = 0x0B40;               // UBioMorphFace*
constexpr size_t BioPawn_HairMesh = 0x0B48;                // USkeletalMeshComponent* m_oHairMesh
constexpr size_t BioPawn_HeadGearMesh = 0x0B50;            // USkeletalMeshComponent* m_oHeadGearMesh (v0.18.62 probe meshas)
static_assert(BioPawn_HairMesh + 8 == BioPawn_HeadGearMesh, "HairMesh, HeadGearMesh");
static_assert(BioPawn_HeadMesh + 8 == BioPawn_MorphHead, "HeadMesh, MorphHead");
constexpr size_t MeshComp_Materials = 0x0224;               // TArray<UMaterialInterface*> (MeshComponent)
constexpr size_t SFXPawnPlayer_AppearanceIDs = 0x14DC;     // int[15]: CasualID, OverrideCasualID, FullBodyID ... OverrideHelmetID
constexpr int SFXPawnPlayer_AppearanceIDCount = 15;
static_assert(SFXPawnPlayer_AppearanceIDs + 4 * (SFXPawnPlayer_AppearanceIDCount - 1) == 0x1514, "appearance IDs end at OverrideHelmetID");
constexpr size_t SFXPawnPlayer_Flags1560 = 0x1560;
constexpr uint32_t SFXPawnPlayer_bUseCasualAppearance = 0x00000001;
constexpr size_t SFXPawnPlayer_CombatAppearance = 0x1564;  // byte
constexpr size_t SFXPawnParty_ForcedHelmetState = 0x105C;  // byte[4] by EHelmetStateController; [0] = Kismet's (v0.21.263)
static_assert(SFXPawnParty_ForcedHelmetState + 4 == 0x1060, "ForcedHelmetState is byte[4] after the flags at 0x1058");

// --- SFXGame.SFXStuntActor / Engine animation (walkaround bodies, probe run 12) -------
constexpr size_t StuntActor_BodyMesh        = 0x0270;  // USkeletalMeshComponent*
constexpr size_t StuntActor_HeadMesh        = 0x0278;  // USkeletalMeshComponent* (v0.18.62 probe meshas)
constexpr size_t StuntActor_HairMesh        = 0x0280;  // USkeletalMeshComponent*
constexpr size_t StuntActor_HeadGearMesh    = 0x0288;  // USkeletalMeshComponent*
static_assert(StuntActor_BodyMesh + 0x18 == StuntActor_HeadGearMesh, "SFXStuntActor mesh parts");
constexpr size_t PrimComp_HiddenFlags       = 0x0168;  // UPrimitiveComponent bitfield holding HiddenGame (Engine_classes.h)
constexpr uint32_t PrimComp_bHidden         = 0x00000004;  // HiddenGame
constexpr size_t DynamicSMActor_StaticMeshComponent = 0x0294;  // UStaticMeshComponent* (Engine_classes.h ADynamicSMActor; InterpActor)
constexpr size_t PrimComp_LocalToWorld      = 0x00C0;  // FMatrix (16 floats, row 3 = origin; v0.18.64 meshas follow)
constexpr size_t SkelComp_SpaceBases         = 0x02B4;  // TArray<FMatrix> (v0.18.65 meshas bones)
constexpr size_t SkelComp_RequiredBones     = 0x02D4;  // TArray<BYTE> bone indices
constexpr size_t SkelComp_ParentAnimComponent = 0x0308; // USkeletalMeshComponent* (v0.18.63 probe meshas follow)
constexpr size_t SkelComp_UpdateFlags        = 0x043C; // bitfield holding bUpdateSkelWhenNotRendered
constexpr uint32_t SkelComp_bUpdateSkelWhenNotRendered = 0x00000004;
constexpr size_t SkelComp_SkeletalMesh      = 0x0258;  // USkeletalMesh*
// v0.21.9 (B3, the glass of a client's own drink): USkeletalMeshComponent.Attachments (SDK LE3 Engine_classes.h), FAttachment
// { Component 0x00, BoneName 0x08, RelativeLocation 0x10, RelativeRotation 0x1C, RelativeScale 0x28 } (Engine_structs.h, 0x34)
constexpr size_t SkelComp_Attachments       = 0x03B8;  // TArray<FAttachment>
constexpr size_t BioWorldInfo_CurrentFaceOnlyVOs = 0x07DC;  // v0.21.237: TArray<UBioSeqAct_FaceOnlyVO*> m_aCurrentFaceOnlyVOs (SDK LE3 SFXGame_classes.h; the crash's own code)
constexpr size_t ActorTrackInst_Actor       = 0x0064;  // v0.21.236: USFXGameActorInterpTrackInst.m_pActor (SDK LE3 SFXGame_classes.h)
constexpr size_t Attachment_Stride          = 0x0034;
constexpr size_t Attachment_BoneName        = 0x0008;  // FName
constexpr size_t StaticMeshComp_StaticMesh  = 0x0260;  // UStaticMesh* (UStaticMeshComponent)
constexpr size_t SkelComp_AnimTreeTemplate  = 0x0268;  // UAnimTree*
constexpr size_t SkelComp_Animations        = 0x0270;  // UAnimNode* (instanced tree root)
constexpr size_t SkelComp_AnimSets          = 0x0320;  // TArray<UAnimSet*>
constexpr size_t AnimSet_Sequences          = 0x0060;  // TArray<UAnimSequence*>
// v0.18.6 (WORKLIST_2026-10-21 T3): SFXGame_classes.h USFXModule_Gestures (an Actor.Modules entry). BioPawn.BeginAnimControl
// keeps the mesh's AnimSets here and sets m_bInMatinee; FinishAnimControl puts them back. A matinee that never finished on
// the pawn leaves it on the scene's anim sets (no idle, walk or run: a T-pose).
constexpr size_t GameEffectManager_GameEffects = 0x0070;   // v0.18.6 (T7.2): SFXModule_GameEffectManager_NativeBase TArray<USFXGameEffect*>
constexpr size_t HUD_CurrentTarget = 0x0700;               // v0.18.10 (B2): SFXSFHandler_HUD.m_pCurrentTarget (AActor*)
// v0.18.10 (B6): USFXDamageType.CE_PlayerFrameBufferEffect (class default; SFXPawn_Player.PlayHit plays it on Shepard);
// USFXGameEffect_DamageOverTime.DamageType (UClass*), USFXGameEffect.Owner
constexpr size_t DamageType_CE_PlayerFrameBufferEffect = 0x00EC;
constexpr size_t GameEffect_Owner = 0x0060, DamageOverTime_DamageType = 0x0094;
constexpr size_t GameEffect_Category = 0x0078;             // v0.18.10 (B1): SFXGame_classes.h USFXGameEffect FName (the power's Name for buffs)
// v0.18.6 (WORKLIST_2026-10-21 D-b): SFXGame_classes.h USFXModule_DamageParty (a squadmate's Actor.Modules entry)
constexpr size_t DamageParty_HealthRegenDelay = 0x0218;      // float (config: 3 s)
constexpr size_t DamageParty_CurrentBleedoutState = 0x0230;  // byte (0 = none)
static_assert(DamageParty_CurrentBleedoutState == DamageParty_HealthRegenDelay + 0x18, "DamageParty layout");
// v0.18.6 (WORKLIST_2026-10-21 T9): SFXGame_classes.h USFXSeqAct_DummyWeaponFire (the Mars turret's shots are this Kismet op)
constexpr size_t DummyFire_Flags184 = 0x0184;
constexpr uint32_t DummyFire_bSuppressDamage = 0x00000080;
constexpr size_t GesturesModule_BackupAnimSets = 0x0100;  // TArray<UAnimSet*> m_aBackupAnimSets
constexpr size_t GesturesModule_Flags174       = 0x0174;
constexpr uint32_t GesturesModule_bInMatinee   = 0x00000001;
static_assert(GesturesModule_Flags174 > GesturesModule_BackupAnimSets + 0x10, "m_bInMatinee follows the backup anim sets");
constexpr size_t AnimSequence_SequenceName  = 0x00F4;  // FName
constexpr size_t AnimNode_NodeName          = 0x00C0;  // FName
constexpr size_t AnimBlendBase_Children     = 0x00E8;  // TArray<FAnimBlendChild>
constexpr size_t AnimBlendChild_Stride      = 0x0040;  // Engine_structs.h FAnimBlendChild
constexpr size_t AnimBlendChild_Name        = 0x0020;  // FName
constexpr size_t AnimBlendChild_Anim        = 0x0028;  // UAnimNode*
constexpr size_t AnimBlendChild_Weight      = 0x0030;  // float (v0.18.102: a BioAnimNodeBlendPoseAndGestures child's weight)
static_assert(AnimBlendChild_Weight == AnimBlendChild_Anim + 8 && AnimBlendChild_Weight + 4 <= AnimBlendChild_Stride, "FAnimBlendChild layout");
constexpr size_t AnimNodeSequence_AnimSeqName = 0x00E8; // FName
constexpr size_t AnimNodeSequence_AnimSeq   = 0x00F0;  // UAnimSequence*
constexpr size_t AnimNodeSequence_Rate      = 0x0110;  // float
constexpr size_t AnimNodeSequence_CurrentTime = 0x0114; // float (v0.18.66 meshas mirror)
constexpr size_t AnimBlendList_ActiveChildIndex = 0x0114; // int

// --- v0.7.0 enemy identity (SFXGame_classes.h ABioAiController / USFXSeqAct_AIFactory2) --------
// SFXAI_NativeBase derives from BioAiController, so every enemy AI has SpawnFactory (None if placed).
constexpr size_t BioAiController_SpawnFactory = 0x054C;   // USFXSeqAct_AIFactory2*
// v0.21.152 (003815, hidden host enemies): the AI's command stack and who turned it off (IsEnabled = no flag set)
constexpr size_t GameAIController_CommandList = 0x04C8;   // UGameAICommand* (GameFramework_classes.h AGameAIController)
constexpr size_t GameAICommand_ChildCommand = 0x0060;     // UGameAICommand*
constexpr size_t SFXAINative_EnabledFlags = 0x05CC;       // int m_nEnabledFlags (SFXGame_classes.h ASFXAI_NativeBase)
constexpr size_t AIFactory2_SpawnPoints = 0x0118;         // TArray<AActor*>

// --- v0.7.0 squad selection (SFXGame_classes.h USFXGUI_TeamSelect / USFXGUIData_TeamSelect,
// SFXGame_structs.h FSelectIdentity). FinalizeParty sets each identity's MemberInPartyPlotLabel.
constexpr size_t TeamSelect_Party = 0x0320;            // TArray<int> (member ids)
constexpr size_t TeamSelect_HenchmenPool = 0x0340;     // USFXGUIData_TeamSelect*
constexpr size_t TeamSelect_Flags358 = 0x0358;
constexpr uint32_t TeamSelect_bIsFinished = 0x00000001;
constexpr size_t TeamSelectData_HenchIdentities = 0x00A0;   // TArray<FSelectIdentity>
constexpr size_t SelectIdentity_Stride = 0x002C;
constexpr size_t SelectIdentity_MemberTag = 0x0000;          // FName
constexpr size_t SelectIdentity_InPartyPlotLabel = 0x0008;   // FName
constexpr size_t SelectIdentity_AvailablePlotLabel = 0x0010; // FName
constexpr size_t SelectIdentity_MemberId = 0x0018;           // int
// v0.18.2 (P8): the outfit choices (SFXGame_structs.h FAppearanceSet, 0x7C; LE3's arrays use the SDK size unpadded, as
// FKeyBind's 0x1C does).
constexpr size_t TeamSelectData_SelectAppearances = 0x00B0;  // TArray<FAppearanceSet>
constexpr size_t AppearanceSet_Stride = 0x007C;
constexpr size_t AppearanceSet_MemberTag = 0x0060;           // FName
constexpr size_t AppearanceSet_PlotLabel = 0x0068;           // FName MemberAppearancePlotLabel (an int plot variable)
constexpr size_t AppearanceSet_AppearanceId = 0x0070;        // int
constexpr size_t AppearanceSet_Value = 0x0074;               // int MemberAppearanceValue
constexpr size_t AppearanceSet_AvailableImage = 0x0010;      // FString (v0.18.5 squad menu: the picture)
constexpr size_t AppearanceSet_DescriptionText = 0x0040;     // TArray<int> stringrefs
constexpr size_t AppearanceSet_CustomToken0 = 0x0050;        // TArray<int>: <CUSTOM0> for each DescriptionText line
static_assert(AppearanceSet_CustomToken0 == AppearanceSet_DescriptionText + 0x10, "SFXGUIData_TeamSelect.AppearanceSet layout");
constexpr size_t AppearanceSet_PlotUnlockCID = 0x0078;       // int plot conditional, 0 = always
// v0.18.3 (P9): the pre-mission weapon loadout screen (SFXGame_classes.h USFXGUI_WeaponSelection : USFXGUIMovie,
// USFXSeqAct_LaunchWeaponSelection). LoadoutLoaded is set by BuildWeaponLoadout from OnWeaponUIDataLoaded.
constexpr size_t WeaponSelection_Flags40C = 0x040C;
constexpr uint32_t WeaponSelection_bLoadoutLoaded = 0x00000008;
constexpr size_t LaunchWeaponSelection_oMovie = 0x0130;     // USFXGUI_WeaponSelection*

// --- v0.8.0 item 24 combos (SFXGame_classes.h ABioPawn.ReplicatedPowerComboInfo, SFXGame_structs.h
// FReplicatedPowerCombo). SFXPowerCustomAction.ReplicatePowerCombo fills it on the detonator in single
// player too (ROLE_Authority); BioPawn.PowerComboInfoUpdated replays it (ClientDoPowerCombo).
constexpr size_t BioPawn_ReplicatedPowerCombo = 0x062C;
constexpr size_t PowerCombo_EffectClass = 0x0000;          // UClass*
constexpr size_t PowerCombo_HitLocation = 0x0008;          // FVector
constexpr size_t PowerCombo_TargetPawn = 0x0014;           // ABioPawn*
constexpr size_t PowerCombo_SourceInstigator = 0x001C;     // ABioPawn*
constexpr size_t PowerCombo_TriggerCounter = 0x0024;       // byte
constexpr size_t PowerCombo_DetonatorPowerID = 0x0025;     // byte
constexpr size_t PowerCombo_SourcePowerID = 0x0026;        // byte

// --- v0.8.0 item 29 galaxy map (SFXGame_classes.h UBioCameraBehaviorGalaxy, USFXGalaxyMapObject) ------
constexpr size_t GalaxyCam_CurrentCluster = 0x03C0;   // USFXCluster*
constexpr size_t GalaxyCam_CurrentSystem = 0x03C8;    // USFXSystem*
constexpr size_t GalaxyCam_CurrentPlanet = 0x03D0;    // UBioPlanet*
constexpr size_t GalaxyObject_DisplayName = 0x00BC;   // int TLK string ref
// v0.18.115 (the user's request 11 Nov: "Orbiting / Scanning / Flying through ..."): m_nCurrentState 1 galaxy, 2 cluster,
// 3 system, 4 planet (orbit, the planet panel), 5 planet scan (SFXGame.txt BioSFHandler_GalaxyMap.Close/Scan,
// BioCameraBehaviorGalaxy.UpdateUITitle); m_aSystemScans (TArray<FSFXSystemScanData> at 0x02DC) holds the system scan
// pulses while they spread (ScanSystem, SFXGameModeGalaxy's exec)
constexpr size_t GalaxyCam_SystemScans = 0x02DC;      // TArray<FSFXSystemScanData> (Data, Count, Max)
constexpr size_t GalaxyCam_CurrentState = 0x04A0;     // int
constexpr size_t GameModeGalaxy_GalaxyCam = 0x00D8;   // v0.18.117: USFXGameModeGalaxy.GalaxyCam (UBioCameraBehaviorGalaxy*), GameModes[11]
// v0.18.118 (galaxywatch probe, the user's decision 11 Nov ~18:45: what a galaxy-map scan writes, before any build).
// SFXGame_classes.h USFXGalaxyMapObject, USFXPlanetFeature, USFXSystem, ASFXInventoryManager; SFXGame.txt
// SFXGameModeOrbital.EndImpact -> SFXPlanetFeature.FeatureProbed -> PerformTransition -> BioWorldInfo.ExecuteStateTransition.
constexpr size_t GalaxyObject_Children = 0x0070;         // TArray<USFXGalaxyMapObject*>
constexpr size_t PlanetFeature_ParticleComponent = 0x012C;   // UParticleSystemComponent*: set once the feature's marker shows (probed)
constexpr size_t PlanetFeature_FeatureTransition = 0x0134;   // int (a plot state transition, -1 none)
constexpr size_t PlanetFeature_TransitionParam = 0x0138;     // int
constexpr size_t PlanetFeature_Flags148 = 0x0148;
constexpr uint32_t PlanetFeature_bHidden = 0x00000002;
constexpr size_t PlanetFeature_FeatureType = 0x014C;         // EFeatureType byte
constexpr size_t System_ReaperAlertLevel = 0x013C;           // float
constexpr size_t System_ScannedPlanets = 0x014C;             // int
constexpr size_t System_Flags150 = 0x0150;
constexpr uint32_t System_bReapersChasePlayer = 0x00000004;
// v0.21.3 (QA 001332: the host's reopened map lost a client's kept alert and Zion's scan): the save record the map reloads.
// SFXGame_classes.h USFXEngine.SavedGalaxyMapRecord 0x0B30 (FGalaxyMapSaveRecord: TArray<FPlanetSaveRecord> Planets 0x0,
// TArray<FSystemSaveRecord> Systems 0x10); SFXGame_structs.h FPlanetSaveRecord (0x18: Probes, PlanetID 0x10, bVisited 1 /
// bShowAsScanned 2 at 0x14), FSystemSaveRecord (0x0C: SystemID, fReaperAlertLevel 0x4, bReapersDetected 1 at 0x8);
// USFXGalaxyMapObject.TableID 0x00B8 (transient; read only to name the record entry in the log)
constexpr size_t GalaxyObject_TableID = 0x00B8;
constexpr size_t SFXEngine_SavedGalaxyMapRecord = 0x0B30;
constexpr size_t GalaxyRecord_Planets = 0x00, GalaxyRecord_Systems = 0x10;
constexpr size_t PlanetRecord_Stride = 0x18, PlanetRecord_ID = 0x10, PlanetRecord_Flags = 0x14;
constexpr uint32_t PlanetRecord_bVisited = 0x1, PlanetRecord_bShowAsScanned = 0x2;
constexpr size_t SystemRecord_Stride = 0x0C, SystemRecord_ID = 0x0, SystemRecord_Alert = 0x4, SystemRecord_Flags = 0x8;
static_assert(GalaxyObject_TableID + 4 == GalaxyObject_DisplayName, "SFXGame_classes.h USFXGalaxyMapObject TableID, DisplayName");
constexpr size_t InvManager_CurrentFuel = 0x0334;            // float (ASFXInventoryManager)
// v0.18.119 (QA's V118 ask: steer the ship by name; clicks miss because the camera follows the ship): the map object's
// actor, the ship marker (m_pCrossHairObject: BioSFHandler_GalaxyMap.Close saves its location as the ship's), the selection
constexpr size_t GalaxyObject_ObjectActor = 0x00A8;          // AActor* (USFXGalaxyMapObject)
constexpr size_t GalaxyCam_GalaxyMap = 0x03B8;               // USFXGalaxy*
constexpr size_t GalaxyCam_CrossHairObject = 0x03E0;         // AActor*
constexpr size_t GalaxyCam_SelectedObject = 0x0400;          // AActor*
constexpr size_t GalaxyCam_ShipMoveSpeed = 0x0480;           // float m_fShipCurrentMovementSpeed
constexpr size_t GalaxyCam_MassRelayObject = 0x0430;         // v0.18.123: AActor* m_pMassRelayObject (the current system's relay)
static_assert(GalaxyCam_MassRelayObject == GalaxyCam_SelectedObject + 0x30, "SFXGame_classes.h UBioCameraBehaviorGalaxy m_pMassRelayObject");
// v0.18.120 (QA 001146: a cluster's systems have no ObjectActor): the selectors pair a map object with the actor shown for it
// (SFXGame_structs.h FSFXGalaxyMapSelector: m_GalaxyMapObject 0x10, m_actor 0x18, 0x30 apart)
constexpr size_t GalaxyCam_SystemSelectors = 0x021C, GalaxyCam_ClusterSelectors = 0x022C, GalaxyCam_GalaxySelectors = 0x023C;  // TArray<FSFXGalaxyMapSelector>
constexpr size_t GalaxySelector_Object = 0x10, GalaxySelector_Actor = 0x18, GalaxySelector_Stride = 0x30;
constexpr size_t GalaxyCam_ClusterActors = 0x026C, GalaxyCam_SelectableActors = 0x029C;   // v0.18.121: TArray<AActor*> m_aClusterActors, m_aSelectableActors
constexpr size_t Planet_Features = 0x012C, Planet_AutoGrantedFeatures = 0x013C;   // v0.18.122: TArray<USFXPlanetFeature*> (UBioPlanet)
// v0.18.126 (QA 001195: `galaxy land` with the site left of the reticle did nothing): USFXGameModeMultiLand.LandingSiteFeature
// (the site under the reticle, AttemptLand's), and EFeatureType FEATURE_LANDINGSITE (SFXGame.txt #13200: INVALID, MINERAL, LABEL,
// PROBES, ARTIFACT, LANDINGSITE, ANOMOLY)
constexpr size_t MultiLand_LandingSiteFeature = 0x0140;      // USFXPlanetFeature*
constexpr uint8_t FeatureType_LandingSite = 5;
// v0.21.41 (V2114-3, me3-qa 001542: `galaxy aim` set LandingSiteFeature, but UpdateReticle -> TestLandingCondition clears it every
// tick unless the reticle points at the site): USFXGameModeMultiLand.ReticleRot (the reticle: ReticlePos = 100 * Vector(ReticleRot),
// a site is under it within SelectDistance of its Position) and its per-tick clamps; USFXPlanetFeature.Position (SFXGame_classes.h
// 8149 / 7067; E:\ME LE 3 DUMP\SFXGame.txt #28815 UpdateReticle, #28817, #28823 TestLandingCondition)
constexpr size_t MultiLand_ReticleRot = 0x00FC, MultiLand_ReticleRotTopLeftClamp = 0x0114, MultiLand_ReticleRotBottomRightClamp = 0x0120;   // FRotator
constexpr size_t MultiLand_SelectDistance = 0x015C;          // float
constexpr size_t PlanetFeature_Position = 0x0108;            // FVector
constexpr size_t PlanetFeature_LandingSiteMapName = 0x00F8;  // FString (e.g. BioP_Kro002)
// v0.21.4 (people session 13 Nov G1, 21:51:06: a mission planet lands from its orbit, game mode 11, camera state 4, no MultiLand):
// the mouse release runs BioSFHandler_PCGalaxyMap.PerformPrimaryAction (SFXGame.txt #20853) -> aUIActionCallbacks[PrimaryAction.Action]
// = SelectGalaxyItem (#19474) -> BioCameraBehaviorGalaxy.HandleSelectPlanet (native). SFXGame_classes.h
// UBioSFHandler_GalaxyMap.oGalaxyCam 0x04E4, UBioSFHandler_PCGalaxyMap.PrimaryAction 0x0598 / EscapeAction 0x05A4
// (SFXGame_structs.h FSFXUIControlState: Text 0x0, Disabled 0x4, Action 0x8), ESFXGalaxyMapUIAction GalaxyAction_PlanetAction 6;
// UBioCameraBehaviorGalaxy.m_pDepotObject 0x0440 (the `galaxy buyfuel` probe: SFXGameModeGalaxy.BuyFuel needs it selected)
constexpr size_t GalaxyGui_GalaxyCam = 0x04E4;
constexpr size_t PCGalaxyGui_PrimaryAction = 0x0598, PCGalaxyGui_EscapeAction = 0x05A4;
constexpr size_t UIControlState_Action = 0x08;
constexpr uint8_t GalaxyAction_PlanetAction = 6;
constexpr size_t GalaxyCam_DepotObject = 0x0440;
static_assert(PCGalaxyGui_PrimaryAction + 0x0C == PCGalaxyGui_EscapeAction && GalaxyCam_DepotObject == GalaxyCam_MassRelayObject + 0x10,
              "SFXGame_classes.h UBioSFHandler_PCGalaxyMap PrimaryAction, UBioCameraBehaviorGalaxy m_pDepotObject");
static_assert(GalaxyCam_SystemSelectors + 0x10 == GalaxyCam_ClusterSelectors && GalaxyCam_ClusterSelectors + 0x10 == GalaxyCam_GalaxySelectors,
              "SFXGame_classes.h UBioCameraBehaviorGalaxy selectors");
static_assert(GalaxyCam_GalaxyMap + 8 == GalaxyCam_CurrentCluster && GalaxyCam_CrossHairObject + 0x20 == GalaxyCam_SelectedObject,
              "SFXGame_classes.h UBioCameraBehaviorGalaxy");
static_assert(PlanetFeature_FeatureTransition + 4 == PlanetFeature_TransitionParam && System_ScannedPlanets + 4 == System_Flags150,
              "SFXGame_classes.h USFXPlanetFeature / USFXSystem");
static_assert(GameModeGalaxy_GalaxyCam == 0x00D8 && GameModeManager_GameModes == 0x0070, "SFXGame_classes.h USFXGameModeGalaxy / USFXGameModeManager");
static_assert(GalaxyCam_CurrentPlanet + 8 == 0x03D8 && GalaxyCam_SystemScans + 0x10 == 0x02EC, "SFXGame_classes.h UBioCameraBehaviorGalaxy");

// --- v0.9.0 stage 5.3 plot mirror (SFXGame_classes.h UBioGlobalVariableTable) ---------------------
// BoolVariables is a bit array of ints; Int/FloatVariables are TMap<int,int/float>: their TSparseArray
// element array is the first TArray of the map, 16-byte elements {Key, Value, HashNextId, HashIndex}
// (free slots hold free-list links there, so every value read this way is confirmed with Get*).
constexpr size_t GlobalVars_IntVariables = 0x0060;
constexpr size_t GlobalVars_FloatVariables = 0x00A8;
constexpr size_t GlobalVars_BoolVariables = 0x00F0;     // TArray<int>
constexpr size_t PlotMapElement_Stride = 16;

// --- v0.8.0 item 26 pickups (SFXGame_classes.h USFXTreasureUseModule: outer = the pickup actor) ------
constexpr size_t TreasureModule_ResourcePercent = 0x00F0;   // int; OnUsed sets it to 0 once taken
constexpr size_t TreasureModule_TreasureType = 0x00F8;      // byte: 0 ammo, 1 medi-gel, 2 credits, 3 grenades
// v0.18.4 (WORKLIST_2026-10-20d S5, the general pickup route; SFXGame_classes.h / Engine_classes.h)
constexpr size_t SavedUse_UseModuleGUID = 0x00E0;           // USFXModule_SavedUse FGuid (authored in the level)
constexpr size_t NodeModule_ItemClass = 0x00F0;             // USFXWeaponUseModule.WeaponClass / USFXWeaponModUseModule.WeaponModClass
constexpr size_t ItemFactory_ItemClass = 0x03AC;            // ASFXWeaponFactory.WeaponClass / ASFXWeaponModFactory.WeaponModClass
constexpr size_t SFXEngine_UseModuleList = 0x0B60;          // USFXEngine TArray<FGuid>: SFXModule_SavedUse.Used adds to it
static_assert(SFXEngine_SavedGalaxyMapRecord + 0x20 + 0x10 == SFXEngine_UseModuleList, "SFXGame_classes.h USFXEngine SavedGalaxyMapRecord, DeadPawnList");
// v0.21.15 (the A1 hardening): APlayerController.myHUD 0x06B4, AHUD bShowHUD (0x05A4, 0x2) and ABioWorldInfo bKismetShowHUD
// (0x09C8, 0x00020000), all from extern/LExSDK/LE3 (Engine_classes.h, SFXGame_classes.h)
constexpr size_t PC_myHUD = 0x06B4;
constexpr size_t HUD_Flags5A4 = 0x05A4;
constexpr uint32_t HUD_bShowHUD = 0x00000002;
constexpr size_t BioWorldInfo_Flags9C8 = 0x09C8;
constexpr uint32_t BioWorldInfo_bKismetShowHUD = 0x00020000;
constexpr size_t PC_CheatManager = 0x06D4;                  // APlayerController.CheatManager (BioCheatManagerNonNative when present)
static_assert(PC_myHUD + 0x20 == PC_CheatManager, "APlayerController myHUD .. CheatManager (LE3 SDK: 0x06B4, 0x06D4)");
static_assert(TreasureModule_ResourcePercent >= SavedUse_UseModuleGUID + 0x10, "the treasure module's fields follow SavedUse's GUID");

// --- Engine.Controller / PlayerController -----------------------------------------
constexpr size_t Controller_Pawn    = 0x03BC;
// v0.21.19 (the user 27 Nov, DECISIONS 4f541bed: the host's Shepard on a client's screen shows its helmet in cutscenes as on
// the host): Engine_classes.h AController.PlayerReplicationInfo; SFXGame_classes.h ASFXPRI_NativeBase.bHideCinematicHelmetPreference
// (0x034C mask 0x20; BioPlayerController.ProcessCinematicModeHelmetSettings hides the helmets when it is set) and
// ASFXPawn_PlayerParty.ForcedHelmetState[4] (by EHelmetStateController: 2 = HSC_Cinematic; EHelmetState 0 default, 3 forced off)
constexpr size_t Controller_PlayerReplicationInfo = 0x03C4;
static_assert(Controller_Pawn + 8 == Controller_PlayerReplicationInfo, "AController: Pawn, PlayerReplicationInfo");
constexpr size_t SFXPRI_Flags34C = 0x034C;
constexpr uint32_t SFXPRI_bHideCinematicHelmetPreference = 0x00000020;
constexpr size_t PlayerParty_ForcedHelmetState = 0x105C;   // uint8_t[4]
constexpr uint8_t HelmetController_Cinematic = 2;
constexpr uint8_t HelmetState_Default = 0, HelmetState_ForcedOff = 3;
constexpr size_t Controller_CurrentPath = 0x03F4;
// v0.18.0 (P4.4): SFXGame.SFXGUI_Elevator / SFXGUIData_Elevator / FElevatorDestinationData (the third player's deck)
constexpr size_t ElevatorGUI_ElevatorData = 0x0310;         // USFXGUIData_Elevator*
constexpr size_t ElevatorGUI_DefaultDestination = 0x0318;   // int: the deck the screen marks as "you are here"
constexpr size_t ElevatorData_Destinations = 0x00A0;        // TArray<FElevatorDestinationData>
constexpr size_t ElevatorDest_Stride = 0x003C;
constexpr size_t ElevatorDest_DestId = 0x0020;
constexpr size_t ElevatorDest_PlotUnlockID = 0x0030;
static_assert(ElevatorGUI_DefaultDestination == ElevatorGUI_ElevatorData + 8, "DefaultDestination follows ElevatorData");   // UReachSpec* (v0.18.0, P4.3: the traversal a custom action follows)
// v0.18.0 (P4.3): SFXGame traversal nodes (APathNode subclasses) and the custom actions SFXGameModeAtlas.TryAutoMantle starts
constexpr size_t MantleNode_MantleDest = 0x0374;    // ASFXNav_LargeMantleNode: ANavigationPoint*
constexpr size_t ClimbNode_ClimbDest   = 0x0374;    // ASFXNav_LargeClimbNode: ANavigationPoint*
constexpr size_t ClimbNode_Flags       = 0x037C;    // bTopNode 0x1
constexpr uint32_t ClimbNode_bTopNode  = 0x00000001;
static_assert(ClimbNode_Flags == ClimbNode_ClimbDest + 8, "bTopNode follows ClimbDest");
constexpr int CustomAction_LargeMantle = 31, CustomAction_ClimbFromBottom = 33, CustomAction_ClimbFromTop = 34;
// v0.18.1 (X18, Save_0009 has no large nodes: MantleMarker, SFXNav_JumpNode, SFXNav_JumpDownNode): reach specs, as
// BioPawn.SpecialMoveTo picks the move from the class of Controller.CurrentPath
constexpr size_t NavPoint_nextNavigationPoint = 0x02EC;   // v0.21.25 (RecipeSteps goto): ANavigationPoint* (Engine_classes.h 5578)
constexpr size_t WorldInfo_NavigationPointList = 0x06B8;  // v0.21.25: AWorldInfo ANavigationPoint* (Engine_classes.h 5114)
constexpr size_t NavPoint_PathList   = 0x02AC;          // ANavigationPoint: TArray<UReachSpec*>
constexpr size_t ReachSpec_EndGuid   = 0x0068;          // v0.21.30 (RecipeSteps goto): UReachSpec.End.Guid (FGuid, Engine_structs.h 147)
constexpr size_t NavPoint_NavGuid    = 0x02DC;          // v0.21.30: ANavigationPoint.NavGuid (FGuid, Engine_classes.h); a cross-level End by GUID
constexpr size_t ReachSpec_EndActor  = 0x0078;          // UReachSpec.End (FActorReference 0x68: FGuid, then AActor* at +0x10)
// v0.18.53 (3 Nov session A2, "crouch, then teleport"): SFXGame_classes.h ABioPawn CustomActions 0x06AC (TArray<UBioCustomAction*>,
// by custom action id); USFXCustomAction_ProceduralMoveBase bAlignPawnBeforeMove 0x0174 bit 0x1, MoveStage 0x0178 (EMS_Sync 0,
// EMS_Start 1); USFXCustomAction_ReachSpecMove MovementPath 0x018C
constexpr size_t BioPawn_CustomActions = 0x06AC;
constexpr size_t ProcMove_Flags174 = 0x0174;
constexpr uint32_t ProcMove_bAlignPawnBeforeMove = 0x1;
constexpr size_t ProcMove_MoveStage = 0x0178;
constexpr uint8_t ProcMove_StageSync = 0;
constexpr size_t ReachSpecMove_MovementPath = 0x018C;
static_assert(BioPawn_CustomActions == BioPawn_CustomActionClasses + 0x10, "BioPawn custom action arrays");
// v0.18.55 (000652: a henchman's mantle is SFXGameContent's SFXCustomAction_AIMantleUp, no ProceduralMoveBase):
// SFXGameContent_classes.h USFXCustomAction_SimpleMoveBase MovementPath 0x0130, bAlignPawnBeforeMove 0x0144 bit 0x1,
// MovePhysics 0x0151 (set by PlayStartAnimation, so the start animation has played once the pawn has it)
constexpr size_t SimpleMove_MovementPath = 0x0130;
constexpr size_t SimpleMove_Flags144 = 0x0144;
constexpr uint32_t SimpleMove_bAlignPawnBeforeMove = 0x1;
constexpr size_t SimpleMove_MovePhysics = 0x0151;
static_assert(SimpleMove_Flags144 == SimpleMove_MovementPath + 0x14, "SimpleMoveBase: MovementPath, MoveDistance, fBlendIn/Out, flags");
constexpr size_t ReachSpec_Start     = 0x008C;          // UReachSpec.Start: ANavigationPoint*
static_assert(ReachSpec_EndActor == ReachSpec_EndGuid + 0x10, "FActorReference: FGuid, then AActor*");
constexpr size_t Controller_MoveTarget = 0x03DC;        // AController: AActor*
constexpr size_t JumpDownNode_Flags  = 0x0398;          // ASFXNav_JumpDownNode.bTopNode 0x1
constexpr size_t LadderNode_Flags    = 0x0398;          // ASFXNav_LadderNode.bTopNode 0x1
constexpr int CustomAction_JumpDown = 30, CustomAction_LadderUp = 46, CustomAction_LadderDown = 47,
              CustomAction_ClimbWallUp = 50, CustomAction_ClimbWallDown = 51;
// v0.18.4 (WORKLIST_2026-10-20d S6, "gap can't be jumped"): the rest of BioPawn.SpecialMoveTo's moves
// (SpecialMoveTo_GapJump / _Boost / _Leap), and the cover mantle / climb SFXGameModeDefault.MantleCover / ClimbCover start.
constexpr int CustomAction_GapJump = 28, CustomAction_BoostDown = 48, CustomAction_BoostUp = 49,
              CustomAction_LeapHumanoid = 52, CustomAction_LeapLarge = 53,
              CustomAction_CoverMantle = 31, CustomAction_CoverClimb = 33;
// v0.21.69 (the user's two-PC run, 12 Dec; me3-qa 002669): BioPawn.CustomActionClasses 11 = SFXCustomAction_HolsterWeapon,
// 12 = SFXCustomAction_DrawWeapon (E:\ME LE 3 DUMP\BioH_Liara_04.txt, SFXPawn_Liara archetype; SFXGame.txt #25760)
constexpr int CustomAction_HolsterWeapon = 11, CustomAction_DrawWeapon = 12;
// v0.21.69 (me3-qa 002670, the probe "physwatch"): APawn.Floor (Engine_classes.h APawn 0x02FC; Actor_Acceleration is above)
constexpr size_t Pawn_Floor = 0x02FC;                    // FVector: the floor normal (0,0,0 when there is none)
static_assert(Actor_Acceleration == Actor_Velocity + 0x0C, "AActor: Velocity, then Acceleration");
constexpr size_t BoostNode_Flags     = 0x0390;          // ASFXNav_BoostNode.bTopNode 0x1
constexpr size_t PC_PlayerInput      = 0x06DC;          // APlayerController.PlayerInput
constexpr size_t BioPlayerInput_bWantsToZoom = 0x03C8;  // v0.21.211: byte (UBioPlayerInput, SFXGame_classes.h LE3), what TightAim sets
static_assert(BioPlayerInput_bWantsToZoom == 0x03C4 + 4, "BioPlayerInput: bUseMouseDampening's flags word, then bWantsToZoom");
// v0.18.109 (user decision D2, 10 Nov: pad power binds as in the base game): SFXGame_classes.h UBioPlayerInput
// m_nmMappedPower 0x338, m_nmMappedPower2 0x340, m_nmMappedPower3 0x348 (FName each): the pad's quick powers, LB tap =
// TryUsePower 0, RB tap = 1, Y release = 2 (Coalesced BioInput.xml Console_WeaponWheelAndQuickPower1 / ..2 / Console_UsePower3)
constexpr size_t BioPlayerInput_MappedPower = 0x0338;
constexpr int kPadMappedPowers = 3;
static_assert(BioPlayerInput_MappedPower + 8 * 7 == 0x0370, "BioPlayerInput: m_nmMappedPower..7, then aGuiStrafe 0x370");
constexpr size_t PlayerInput_RawJoyUp = 0x01D0;         // UPlayerInput float: forward (the game's mantle needs > 0.8)
constexpr size_t PlayerInput_aBaseY = 0x0194;           // v0.21.24 (RecipeSteps goto): UPlayerInput.aBaseY (Engine_classes.h 26257), the raw forward axis (W = 1)
constexpr size_t PC_TargetViewRotation = 0x0640;
constexpr size_t PC_BlendedTargetViewRotation = 0x064C;
constexpr size_t PC_PlayerCamera    = 0x0684;
// v0.18.4 (WORKLIST_2026-10-20d S8, X11 screen shake): where the camera keeps its shakes (Engine_classes.h ACamera,
// UCameraModifier_CameraShake; SFXGame_classes.h USFXCameraModifier_ScreenShake; GameFramework_structs.h FScreenShakeStruct)
constexpr size_t Camera_ModifierList = 0x0350;          // TArray<UCameraModifier*>
constexpr size_t CameraShakeMod_ActiveShakes = 0x0080;  // UCameraModifier_CameraShake TArray<FCameraShakeInstance>
constexpr size_t CameraShakeInst_SourceShake = 0x0058;  // FCameraShakeInstance UCameraShake*
constexpr size_t ScreenShakeMod_Shakes = 0x0080;        // USFXCameraModifier_ScreenShake TArray<FScreenShakeStruct>
constexpr size_t ScreenShake_Stride = 0x0078;           // sizeof(FScreenShakeStruct) (SFXPlayerController.CoverShake is 0x78)
constexpr size_t ScreenShake_ShakeName = 0x0048;        // FName
constexpr size_t ScreenShake_RotAmplitude = 0x0000;     // v0.18.6 (T7.6): GameFramework_structs.h FScreenShakeStruct
constexpr size_t ScreenShake_TimeDuration = 0x0054;     // float
static_assert(ScreenShake_TimeDuration == ScreenShake_ShakeName + 0x0C, "TimeToGo, then TimeDuration after the name");
constexpr size_t PC_ViewTarget      = 0x069C;
constexpr size_t PC_Flags77C        = 0x077C;
constexpr size_t PC_bIgnoreMoveInput = 0x0781;     // byte counter (PlayerController.IgnoreMoveInput)
constexpr size_t PC_bIgnoreLookInput = 0x0782;     // byte counter (PlayerController.IgnoreLookInput)
constexpr uint32_t PC_bCinematicMode         = 0x00020000;
constexpr uint32_t PC_bCinemaDisableInputMove = 0x00040000;
constexpr uint32_t PC_bCinemaDisableInputLook = 0x00080000;

// --- Engine.Camera ------------------------------------------------------------------
constexpr size_t Camera_CameraCachePOV = 0x0448;   // FTPOV {FVector Loc; FRotator Rot; float FOV} at +0
// v0.21.58 (me3-qa 002221): Engine.SeqAct_Gate (LExSDK LE3 Engine_classes.h USeqAct_Gate: AutoCloseCount 0xF8, CurrentCloseCount
// 0xFC, bOpen bit 0 of 0x100)
constexpr size_t SeqActGate_Flags100 = 0x0100;
constexpr uint32_t SeqActGate_bOpen  = 0x00000001;
// v0.21.223: character creation (SFXGame_classes.h UBioSFHandler_NewCharacter) and the new player's record (USFXEngine.ProgressPlayer,
// SFXGame_structs.h FPlayerInfoEx)
constexpr size_t NewCharacter_lstSpawnableClasses = 0x0394;    // TArray<UClass*> (SFXPawn_PlayerSoldier ... SFXPawn_PlayerEngineer)
constexpr size_t NewCharacter_UnlockedBonusTalents = 0x03B4;   // TArray<FBonusTalentData>
constexpr size_t NewCharacter_BioMorphFrontEnd = 0x04A4;       // UBioMorphFaceFrontEnd*
constexpr size_t NewCharacter_nDefaultClass = 0x04E4;          // int32, index into lstSpawnableClasses
constexpr size_t SFXEngine_ProgressPlayer = 0x0A90;            // FPlayerInfoEx
constexpr size_t PlayerInfoEx_CharacterClass = 0x20;
constexpr uint32_t SFXEngine_bNewPlayer = 0x00020000;          // in SFXEngine_FlagsDEC
// v0.18.18 (WORKLIST_2026-10-25c N3): the game's black screen (SFXGame_classes.h UBioSFHandler_BlackScreen : SFXGUIMovieLegacyAdapter)
constexpr size_t BlackScreen_CurrentAlpha = 0x0344;   // float, 0 clear .. 100 black (Flash alpha: read 100.00 with the screen up, me3-qa 001999)
constexpr size_t BlackScreen_DisplayMode  = 0x0350;   // byte BlackScreenDisplayModes: 0 None, 1 TurnBlackOn, 2 TurnBlackOff, 3 FadeToBlack, 4 FadeFromBlack
constexpr size_t SFXCamera_CurrentCameraMode = 0x0558;   // USFXCameraMode* (ASFXCameraNativeBase, v0.7.0)

// --- Engine.WorldInfo / SFXGame.BioWorldInfo ----------------------------------------
constexpr size_t WorldInfo_StreamingLevels = 0x03E4; // TArray<ULevelStreaming*>
constexpr size_t WorldInfo_Game            = 0x06B0; // AGameInfo* (ASFXGame)
constexpr size_t WorldInfo_PawnList        = 0x06C8;
constexpr size_t BioWorldInfo_ConversationManager = 0x0948;
// v0.18.34 (WORKLIST_2026-10-31 H1): SFXGame_classes.h ABioWorldInfo m_WorldStreamingStates (TArray<FWorldStreamingState>),
// the names BioSeqAct_SetStreamingState turns on (BioWorldInfo.SetStreamingState); BioTriggerStream picks its state by them.
// FWorldStreamingState (SFXGame_structs.h): FName Name 0x0, Enabled bit 0 of the dword at 0x8; 0xC per entry.
constexpr size_t BioWorldInfo_WorldStreamingStates = 0x085C;
constexpr size_t WorldStreamingState_Name    = 0x0000;
constexpr size_t WorldStreamingState_Flags   = 0x0008;   // bit 0 Enabled
constexpr size_t WorldStreamingState_Size    = 0x000C;
// v0.18.35 (WORKLIST_2026-10-31c K2): SFXGame_classes.h ABioTriggerStream StreamingStates (TArray<FBioStreamingState>) at
// 0x2B4; FBioStreamingState (SFXGame_structs.h, 0x40 per entry): FName StateName 0x0. A state name our trigger uses is
// taken from here when EngineBridge::FindName misses it.
constexpr size_t BioTriggerStream_StreamingStates = 0x02B4;
constexpr size_t BioStreamingState_StateName = 0x0000;
constexpr size_t BioStreamingState_LoadChunkNames = 0x0030;   // v0.21.259: TArray<FName>
constexpr size_t BioStreamingState_Size      = 0x0040;
// v0.4.5: pausing (Engine_classes.h AWorldInfo, SFXGame_classes.h ASFXGRI). Every single-player
// pause goes through BioWorldInfo.PauseGame, which only sets bPlayersOnly while
// SFXGRI.bPauseForCommand is set (ME3 multiplayer has it clear).
constexpr size_t WorldInfo_Pauser      = 0x0670;   // APlayerReplicationInfo* (GameInfo.SetPause)
constexpr size_t WorldInfo_GRI         = 0x06A8;   // AGameReplicationInfo* (ASFXGRI in ME3)
// v0.18.14 (K1): the real-time clock (Engine_classes.h AWorldInfo); it starts again at 0 in every new world
constexpr size_t WorldInfo_RealTimeSeconds = 0x0754;   // float
static_assert(WorldInfo_RealTimeSeconds == 0x0754 && WorldInfo_GRI == 0x06A8, "SDK LE3 AWorldInfo");
constexpr size_t WorldInfo_Flags7C0    = 0x07C0;
constexpr uint32_t WorldInfo_bPlayersOnly        = 0x00000400;
constexpr uint32_t WorldInfo_bPlayersOnlyPending = 0x00000800;
constexpr size_t SFXGRI_Flags378       = 0x0378;
constexpr uint32_t SFXGRI_bPauseForCommand = 0x00000004;
// v0.6.0 difficulty (SFXGame_classes.h ASFXGRI / USFXDifficultyHandler). Applied the way the options
// menu does it: CurrentDifficulty, bNeedsUpdate, then SFXDifficultyHandler.Update(). Runtime only:
// each new world re-reads the profile (SFXProfileSettings setting id 32).
constexpr size_t SFXGRI_DifficultyHandler = 0x0340;            // USFXDifficultyHandler*
constexpr size_t DifficultyHandler_Flags0FC = 0x00FC;
constexpr uint32_t DifficultyHandler_bNeedsUpdate = 0x00000001;
constexpr size_t DifficultyHandler_CurrentDifficulty = 0x0100; // EDifficultyOptions DO_Level1..5 = 0..4
// Transient, recomputed by Update(): multiplier on damage dealt by non-player, non-henchman pawns
// (SFXModule_Damage picks it as DamageCalc.Global_DifficultyMultiplier). v0.6.0 enemy scaling.
constexpr size_t DifficultyHandler_OutAIDamageScale = 0x00C4;

// --- Engine.LevelStreaming ----------------------------------------------------------
constexpr size_t LevelStreaming_PackageName = 0x0098;
constexpr size_t LevelStreaming_LoadedLevel = 0x00A0; // ULevel* (transient; non-null once loaded)
constexpr size_t LevelStreaming_Flags       = 0x00CC;
constexpr uint32_t LevelStreaming_bIsVisible       = 0x00000001;
constexpr uint32_t LevelStreaming_bHasLoadRequestPending = 0x00000004;
constexpr uint32_t LevelStreaming_bShouldBeLoaded  = 0x00000200;
constexpr uint32_t LevelStreaming_bShouldBeVisible = 0x00000400;

// --- Engine.Inventory / InventoryManager -------------------------------------------
constexpr size_t Inventory_Next             = 0x02A8;  // AInventory* Inventory (linked list)
constexpr size_t InvManager_InventoryChain  = 0x0280;  // AInventory*
// v0.21.4 (A2: a played squadmate could not put the flamethrower down): AInventoryManager.PendingWeapon (Engine_classes.h 0x0288),
// the weapon a switch asked for (InternalSetCurrentWeapon: SetPendingWeapon, then the old weapon's TryPutDown)
constexpr size_t InvManager_PendingWeapon   = 0x0288;  // AWeapon*
static_assert(InvManager_PendingWeapon == InvManager_InventoryChain + 8, "Engine_classes.h AInventoryManager PendingWeapon");
// v0.21.172 (E4009-1): SFXGame_classes.h ASFXShield_Base: FScaledFloat MaxShields 0x02E4 (its Value at +0x20), CurrentShields 0x03C4
constexpr size_t Shield_MaxShieldsValue     = 0x02E4 + 0x20;  // float
constexpr size_t Shield_CurrentShields      = 0x03C4;         // float
constexpr size_t Shield_MaxEnemyRecharge    = 0x03CC;         // float (v0.21.177: MaxEnemyShieldRecharge, a share of the max; 0 = all of it)
constexpr size_t Shield_RegenTimer          = 0x03D0;         // float (v0.21.174; CurrentShields, OldCurrentShields, MaxEnemyShieldRecharge, this)
static_assert(Shield_RegenTimer == Shield_CurrentShields + 0x0C, "SFXGame_classes.h ASFXShield_Base ShieldRegenTimer");
static_assert(Shield_MaxEnemyRecharge == Shield_CurrentShields + 0x08, "SFXGame_classes.h ASFXShield_Base MaxEnemyShieldRecharge");
static_assert(Shield_MaxShieldsValue == 0x0304, "SFXGame_classes.h ASFXShield_Base MaxShields.Value");

// --- Engine.SequenceOp / SequenceEvent (Kismet) -------------------------------------
constexpr size_t SeqOp_InputLinks      = 0x0088;       // TArray<FSeqOpInputLink> (v0.17.0; FString LinkDesc at 0, stride 0x28)
constexpr size_t SeqInputLink_Stride   = 0x0028;
// v0.18.0 (P3.2): SFXGame.SFXSelectionModule (a pawn's Modules entry): m_bTargetable 0x1, m_bCombatTargetable 0x2
constexpr size_t SelectionModule_Flags = 0x00C0;
constexpr uint32_t SelectionModule_bTargetable = 0x00000001;
constexpr uint32_t SelectionModule_bCombatTargetable = 0x00000002;
constexpr size_t SeqInputLink_Flags    = 0x0024;       // v0.18.0: bHasImpulse (0x1), bDisabled (0x2) (FSeqOpInputLink, Engine_structs.h)
constexpr uint32_t SeqInputLink_bHasImpulse = 0x00000001;
constexpr uint32_t SeqInputLink_bDisabled   = 0x00000002;   // v0.18.15 (L1): the sequence never activates a disabled input
constexpr size_t SeqInputLink_QueuedActivations = 0x0020;   // int
static_assert(SeqInputLink_Flags + 4 == SeqInputLink_Stride, "the flags word ends FSeqOpInputLink");
static_assert(SeqInputLink_QueuedActivations + 4 == SeqInputLink_Flags, "SDK LE3 FSeqOpInputLink.QueuedActivations");
constexpr size_t SeqOp_OutputLinks     = 0x0098;       // TArray<FSeqOpOutputLink>
constexpr size_t SeqOp_ActivateCount   = 0x00CC;       // int, transient
constexpr size_t SeqOutputLink_Stride  = 0x0034;       // FSeqOpOutputLink
constexpr size_t SeqOutputLink_Links   = 0x0000;       // TArray<FSeqOpOutputInputLink>
constexpr size_t SeqOutputLink_Flags   = 0x0030;
constexpr uint32_t SeqOutputLink_bHasImpulse = 0x00000001;
constexpr uint32_t SeqOutputLink_bDisabled   = 0x00000002;   // v0.18.92 (census C2): SDK LE3 FSeqOpOutputLink.bDisabled (+0x30 bit 2)
constexpr size_t SeqOutputInputLink_Stride = 0x000C;   // FSeqOpOutputInputLink { USequenceOp* LinkedOp; int InputLinkIdx; }
constexpr size_t SeqOutputInputLink_LinkedOp = 0x0000;
constexpr size_t SeqOutputInputLink_InputLinkIdx = 0x0008;   // v0.15.0
constexpr size_t SeqObj_ParentSequence = 0x0070;       // USequence*
// v0.18.8 (R3): SFXSeqAct_HenchmanUseInteractionPoint (SDK SFXGame_classes.h)
constexpr size_t HenchUseIP_InteractionPoint = 0x0114;  // AActor* (an SFXNav_InteractionPoint)
constexpr size_t HenchUseIP_Flags = 0x0120;             // m_bStartedInteraction 0x1, m_bDone 0x2, m_bSuccess 0x4
constexpr uint32_t HenchUseIP_bDone = 0x00000002;
static_assert(HenchUseIP_Flags == HenchUseIP_InteractionPoint + 0x0C, "SFXSeqAct_HenchmanUseInteractionPoint layout");
constexpr size_t Sequence_Flags        = 0x01B0;
constexpr uint32_t Sequence_bEnabled   = 0x00000002;
constexpr size_t SeqEvent_ActivationTime = 0x010C;     // float
constexpr size_t SeqEvent_ReTriggerDelay = 0x0118;     // float
// v0.18.74 (O3): USeqEvent_TakeDamage (DamageTypes 0x128, MinDamageAmount 0x15C, DamageThreshold 0x160, CurrentDamage 0x164)
constexpr size_t SeqEvtTakeDamage_DamageTypes = 0x0128;      // TArray<UClass*>
constexpr size_t SeqEvtTakeDamage_MinDamageAmount = 0x015C;  // float
constexpr size_t SeqEvtTakeDamage_DamageThreshold = 0x0160;  // float
constexpr size_t SeqEvtTakeDamage_CurrentDamage = 0x0164;    // float
constexpr size_t SeqEvent_WhoTriggers  = 0x0125;       // byte (EWhoTriggers: 0 PlayerOnly, 1 PlayerOnlyLocal, 2 PlayerAndSquad, 3 Everyone, 4 TagList)
constexpr uint8_t WT_PlayerOnly = 0, WT_PlayerOnlyLocal = 1, WT_TagList = 4;
constexpr size_t SeqEvent_Originator   = 0x00FC;       // AActor*
constexpr size_t SeqEventUsed_InteractDistance = 0x0160;  // float (SeqEvent_Used)
constexpr size_t SeqEventUsed_Flags            = 0x0164;
constexpr uint32_t SeqEventUsed_bAimToInteract = 0x00000001;
constexpr size_t SeqEvent_Instigator   = 0x0104;       // AActor*
constexpr size_t SeqEvent_TriggerCount = 0x0110;       // int
constexpr size_t SeqEvent_MaxTriggerCount = 0x0114;    // int (0 = unlimited)
// v0.21.7 (G1): SFXGame.BioSeqEvt_GalaxyMap (SDK LE3 SFXGame_classes.h UBioSeqEvt_GalaxyMap): the map's Kismet notices
constexpr size_t GalaxyMapEvt_sEvent         = 0x0128;  // FString ("PlanetLanding", "CloseMap", ...)
constexpr size_t GalaxyMapEvt_EventParameter = 0x0138;  // FName
static_assert(GalaxyMapEvt_sEvent + 0x10 == GalaxyMapEvt_EventParameter, "BioSeqEvt_GalaxyMap layout");
constexpr size_t SeqEvent_Flags        = 0x0120;
constexpr uint32_t SeqEvent_bEnabled   = 0x00000001;
// v0.13.0 (stage 9 §1, story borrows a squadmate): what Kismet is doing with a pawn right now.
constexpr size_t Actor_LatentActions   = 0x00F0;       // TArray<USeqAct_Latent*> (latent actions targeting this actor)
constexpr size_t SeqOp_VariableLinks   = 0x00A8;       // TArray<FSeqVarLink>
constexpr size_t SeqVarLink_Stride     = 0x004C;       // FSeqVarLink
constexpr size_t SeqVarLink_LinkedVariables = 0x0000;  // TArray<USequenceVariable*>
constexpr size_t SeqOp_Flags           = 0x00D4;
constexpr uint32_t SeqOp_bActive       = 0x00000001;
constexpr size_t Sequence_ActiveSequenceOps = 0x00EC;  // TArray<USequenceOp*> (running latent ops)
constexpr size_t SeqVarObject_ObjValue = 0x00AC;       // UObject* (SeqVar_Object)
constexpr size_t SeqVar_VarName        = 0x0088;       // v0.18.61: FName (USequenceVariable, SDK LE3 Engine_classes.h)
constexpr size_t SeqVarBool_bValue     = 0x0090;       // v0.18.61: int (USeqVar_Bool)
static_assert(SeqVarBool_bValue == SeqVar_VarName + 0x08, "SeqVar_Bool.bValue follows SequenceVariable.VarName");
static_assert(Sequence_ActiveSequenceOps == SeqOp_Flags + 0x18, "Sequence fields follow SequenceOp (0xD9, aligned 0xDC)");
// v0.15.0 (3-player session fixes): what a use leads to (inside sequence references), matinee state, spawner state.
constexpr size_t Sequence_SequenceObjects = 0x00DC;    // TArray<USequenceObject*>
static_assert(Sequence_SequenceObjects + 0x10 == Sequence_ActiveSequenceOps, "Sequence.SequenceObjects precedes ActiveSequenceOps");
constexpr size_t SeqRef_oSequenceReference = 0x01B4;   // USequence* (SequenceReference)
constexpr size_t SeqActSetObject_Value = 0x0100;       // v0.21.159: UObject* (USeqAct_SetObject, SDK LE3 Engine_classes.h)
constexpr size_t SeqActSetObject_DefaultValue = 0x00F8;
static_assert(SeqActSetObject_Value == SeqActSetObject_DefaultValue + 8, "SeqAct_SetObject: DefaultValue, Value");
constexpr size_t SeqVarLink_LinkDesc   = 0x0010;       // FString (FSeqVarLink)
constexpr size_t SeqVarObjectList_ObjList = 0x00B8;    // v0.18.15 (L1): TArray<UObject*> (USeqVar_ObjectList, SDK LE3 Engine_classes.h)
static_assert(SeqVarObjectList_ObjList == SeqVarObject_ObjValue + 0x0C, "SeqVar_ObjectList.ObjList follows SeqVar_Object's fields");
constexpr size_t Interp_GroupInst      = 0x012C;       // TArray<UInterpGroupInst*> (SeqAct_Interp)
constexpr size_t Interp_InterpData     = 0x0154;       // UInterpData*
constexpr size_t Interp_PlayRate       = 0x016C;       // float (v0.18.6, D-a: Engine_classes.h USeqAct_Interp)
constexpr size_t Interp_Position       = 0x0170;       // float
constexpr size_t Interp_Flags          = 0x0180;
constexpr uint32_t Interp_bIsPlaying   = 0x00000002;
constexpr uint32_t Interp_bPaused      = 0x00000004;
constexpr uint32_t Interp_bLooping     = 0x00000040;
constexpr size_t InterpGroupInst_Group = 0x0070;       // UInterpGroup*
constexpr size_t InterpGroupInst_GroupActor = 0x0078;  // AActor*
constexpr size_t InterpGroup_GroupName = 0x0090;       // FName
constexpr size_t InterpGroup_InterpTracks = 0x0068;     // TArray<UInterpTrack*> (v0.18.4 S2.4: does it move its actor?)
// v0.18.6 (WORKLIST_2026-10-21 T4.3): Engine_classes.h UInterpTrackMove.PosTrack (FInterpCurveVector: Points first),
// Core_structs.h FInterpCurvePointVector (InVal first; 0x29 bytes packed to 4), UInterpData.InterpLength.
constexpr size_t InterpTrackMove_PosTrackPoints = 0x0090;   // TArray<FInterpCurvePointVector>
constexpr size_t InterpCurvePointVector_Stride = 0x002C;
constexpr size_t InterpData_InterpLength = 0x00C0;           // float
constexpr size_t InterpData_InterpGroups = 0x0090;     // TArray<UInterpGroup*>
static_assert(InterpData_InterpLength > InterpData_InterpGroups + 0x10, "InterpLength follows the groups");
constexpr size_t AIFactory2_PendingSpawnedPawns = 0x0138;  // TArray<APawn*>
constexpr size_t AIFactory2_DeadCount  = 0x0164;       // int
constexpr size_t AIFactory2_Flags      = 0x0168;
constexpr uint32_t AIFactory2_bAllSpawned = 0x00000001, AIFactory2_bAllDead = 0x00000002, AIFactory2_bAbortSpawns = 0x00000004;
static_assert(AIFactory2_PendingSpawnedPawns == AIFactory2_SpawnPoints + 0x20, "AIFactory2: SpawnPoints, SubSpawns, PendingSpawnedPawns");

// --- SFXGame.SFXDoor ----------------------------------------------------------------
constexpr size_t Door_CurrentDoorState = 0x03D8;   // ESFXDoorState
constexpr size_t Door_Flags3D4 = 0x03D4;           // v0.18.1: m_bOpenWhenInteractedWhileUnlocked 0x1 (else Kismet opens it)
constexpr uint32_t Door_bOpenWhenInteracted = 0x00000001;
static_assert(Door_Flags3D4 + 4 == Door_CurrentDoorState, "the flags word sits before m_CurrentDoorState");
enum DoorState : uint8_t { EDS_Closed = 0, EDS_Open, EDS_Hackable, EDS_PlotLocked, EDS_Disabled, EDS_Delayed, EDS_DelayedActive };

// --- SFXGame.SFXSaveGame / SFXEngine ------------------------------------------------
constexpr size_t SFXEngine_CurrentSaveGame = 0x0D48;
constexpr size_t SFXEngine_FlagsDEC = 0x0DEC;              // USFXEngine (SFXGame_classes.h): CopySaveToSkynet ... bCanWriteSaveToStorage 0x10
constexpr uint32_t SFXEngine_bCanWriteSaveToStorage = 0x00000010;
constexpr size_t SaveGame_Filename = 0x0384;       // FString
constexpr size_t SaveGame_HenchmanRecords = 0x0424;// TArray<FHenchmanSaveRecord>
constexpr size_t HenchmanRecord_Stride = 0x007C;
constexpr size_t HenchmanRecord_Tag = 0x0060;
constexpr size_t HenchmanRecord_LoadoutWeapons = 0x0030;   // FName[6] (v0.10.0 loadout probe)
constexpr size_t HenchmanRecord_CharacterLevel = 0x0070;
constexpr size_t HenchmanRecord_TalentPoints = 0x0074;
// v0.13.0 (stage 9 §3, loadouts): the live records the squad screen edits (SFXSeqAct_ChooseLoadoutBase.
// ApplyHenchmanLoadout) and SFXPawn_Henchman.CreateWeapons reads; the save is filled from them.
constexpr size_t SFXEngine_HenchmanRecords = 0x0B90;       // TArray<FHenchmanSaveRecord>
constexpr size_t SFXEngine_PlayerVariables = 0x0CD0;       // TMap<FName,int> (weapon unlocks: GetPlayerVariable(class name))
constexpr size_t PlayerVarElement_Stride = 20;             // TSetElement<TPair<FName,int>>: key 0, value 8, hash next/index
constexpr size_t PlayerVarElement_Value = 8;
constexpr size_t SFXEngine_PlayerLoadoutWeapons = 0x0D18;  // FName[6]
static_assert(SFXEngine_PlayerLoadoutWeapons + 0x30 == SFXEngine_CurrentSaveGame, "PlayerLoadoutWeapons ends at CurrentSaveGame");
// v0.14.0 (stage 9 F1, store purchases): SFXGUI_Store (the open store screen; config on its class default
// object) and SFXGUIData_Store (a store's item list), SFXInventoryManager.Credits.
constexpr size_t Store_StoreItems           = 0x0424;  // TArray<FStoreItemData> (the list on screen)
constexpr size_t Store_GlobalStoreDiscounts = 0x04A4;  // TArray<FGlobalStoreDiscount> (config)
constexpr size_t Store_WeaponUpgradeCosts   = 0x04B4;  // TArray<int> (config)
constexpr size_t Store_StoreGUIData         = 0x04FC;  // USFXGUIData_Store*
constexpr size_t Store_NestedStoreGUIData   = 0x0504;  // USFXGUIData_Store*
constexpr size_t Store_NewGamePlusID        = 0x0554;  // int (1690)
constexpr size_t Store_MaxWeaponLevel_Normal = 0x0558; // int (5); NGP 10 at +4
constexpr size_t Store_MaxWeaponLevel_NGP   = 0x055C;
constexpr size_t Store_WeaponLevelIncrease_Normal = 0x0560;   // int (1)
constexpr size_t Store_WeaponLevelIncrease_NGP    = 0x0564;   // int (3)
constexpr size_t Store_Flags56C             = 0x056C;
constexpr uint32_t Store_bIsFinished        = 0x00000002;
constexpr size_t StoreData_StoreItemArray   = 0x01D4;  // TArray<FStoreItemData>
constexpr size_t StoreData_MallStoreArray   = 0x01F4;  // v0.18.53: TArray<USFXGUIData_Store*> (SDK LE3 SFXGame_classes.h USFXGUIData_Store)
constexpr size_t StoreGUIAct_StorefrontClass = 0x0110;   // v0.17.0 (P4.3): UClass* (USFXSeqAct_StoreGUI; its default object holds the stock)
constexpr size_t StoreGUIAct_StockData = 0x0120;        // USFXGUIData_Store* m_StoreStockData (transient: only while the store is open)
constexpr size_t StoreData_DiscountUnlockID = 0x0220;  // int (-1 = markup)
constexpr size_t StoreData_DiscountPercent  = 0x0224;  // float
constexpr size_t StoreData_MarkupPercent    = 0x0228;  // float
constexpr size_t StoreItem_Stride           = 0x0134;  // FStoreItemData (0x131, 4-aligned)
constexpr size_t StoreItem_ChoiceName       = 0x0010;  // FString ChoiceEntry.sChoiceName
constexpr size_t StoreItem_srChoiceName     = 0x0078;  // int ChoiceEntry.srChoiceName (FSFXChoiceEntry; v0.18.34 H11: the name the screen fills in)
constexpr size_t StoreItem_ShownCost        = 0x0088;  // int ChoiceEntry.nOptionalPaneItemValue (what the screen shows)
constexpr size_t StoreItem_ItemClassName    = 0x009C;  // FString
constexpr size_t StoreItem_PlotPurchaseID   = 0x00AC;  // TArray<int>
constexpr size_t StoreItem_PVsToIncrement   = 0x00DC;  // TArray<FString>
constexpr size_t StoreItem_ItemConditionals = 0x00FC;  // TArray<int>
constexpr size_t StoreItem_BaseCost         = 0x010C;
constexpr size_t StoreItem_PlotUnlockID     = 0x0110;
constexpr size_t StoreItem_PlotUnlockConditionalID = 0x0114;
constexpr size_t StoreItem_PlotPurchaseInt  = 0x011C;
constexpr size_t StoreItem_Value            = 0x0128;  // float
constexpr size_t StoreItem_ItemType         = 0x0130;  // byte EItemType
static_assert(((StoreItem_ItemType + 1 + 3) & ~size_t(3)) == StoreItem_Stride, "FStoreItemData stride");
constexpr size_t GlobalStoreDiscount_Stride = 0x0014;  // { FString PlayerVariable; float DiscountStrength; }
constexpr size_t GlobalStoreDiscount_Strength = 0x0010;
constexpr size_t InvManager_Credits         = 0x0314;  // int (SFXInventoryManager)
// EItemType (SFXGUIData_Store)
enum StoreItemType : uint8_t { TYPE_MOD = 0, TYPE_QUEST, TYPE_DECORATION, TYPE_WEAPON, TYPE_WEAPONUPGRADE, TYPE_HELMET, TYPE_TORSO,
    TYPE_SHOULDERS, TYPE_LEGS, TYPE_ARMS, TYPE_UNIQUEARMOR, TYPE_PARTBASEDARMOR, TYPE_MEDIGEL, TYPE_POWER, TYPE_TALENTRESET,
    TYPE_INTELREWARD, TYPE_NESTEDCATEGORY, TYPE_RETURN, TYPE_INTELSUMMARY };

// SFXPlayerSquadLoadoutData (config, read on the class default object): one weapon list per group.
constexpr size_t LoadoutData_WeaponGroups = 0x00B8;        // TArray<FLoadoutWeaponInfo> AssaultRifles, then 5 more 0x10 apart
constexpr size_t LoadoutData_GroupStride = 0x0010;
constexpr size_t LoadoutWeaponInfo_Stride = 0x0018;        // { FName className; FName UnlockPlotId; int Rating; flags }
constexpr size_t LoadoutWeaponInfo_ClassName = 0x0000;
static_assert(LoadoutData_WeaponGroups + 5 * LoadoutData_GroupStride == 0x0108, "HeavyWeapons at 0x108");

// --- SFXGame.BioConversationManager / Controller / Conversation --------------------
constexpr size_t ConvManager_ActiveConversations = 0x00C8; // TArray<UBioConversationController*>
constexpr size_t ConvController_SubTitle      = 0x00F8;    // FString
constexpr size_t ConvController_ConvData      = 0x0284;    // UBioConversation*
constexpr size_t ConvController_CurrentEntry  = 0x02EC;
constexpr size_t ConvController_SelectedReply = 0x02F4;
constexpr size_t ConvController_CurrentReply  = 0x02F8;
constexpr size_t ConvController_NodeStateFlags = 0x031C;
constexpr size_t SeqActPossess_PawnToPossess = 0x00F8;     // Engine_classes.h USeqAct_Possess: APawn* PawnToPossess (v0.21.256)
constexpr size_t ConvController_LineMatinee   = 0x02DC;    // USeqAct_Interp* m_pCurrentLineMatinee (v0.21.255)
constexpr size_t ConvController_NodePlayTimer = 0x0308;    // float m_fNodePlayTimer
constexpr size_t ConvController_DelayedReplyChoice = 0x032C;
constexpr size_t ConvController_CurrentReplyIndices = 0x00D8;   // TArray<int>
constexpr size_t ConvController_Flags358      = 0x0358;
constexpr uint32_t ConvController_bConversationEnded = 0x00000002;
constexpr uint32_t ConvController_bCurrentlyAmbient  = 0x00000080;
constexpr uint32_t ConvController_bKismetInitiated   = 0x00004000;
// v0.18.31 (WORKLIST_2026-10-28 D1): who is in an ambient talk (SFXGame_classes.h UBioConversationController)
constexpr size_t ConvController_Owner         = 0x0294;    // AActor*
constexpr size_t ConvController_Player        = 0x029C;    // AActor*
constexpr size_t ConvController_Speaker       = 0x02A4;    // AActor*
constexpr size_t ConvController_PrevSpeaker   = 0x02AC;    // AActor*
constexpr size_t ConvController_Listener      = 0x02B4;    // AActor*
constexpr size_t ConvController_EvtSysSeq     = 0x02E4;    // USequence* (the conversation's Node_Data_Sequence)
static_assert(ConvController_ConvData + 2 * 8 == ConvController_Owner, "m_pConvData, m_pManager, m_pOwner");
static_assert(ConvController_Listener + 6 * 8 == ConvController_EvtSysSeq, "m_pListener .. m_pEvtSysSeq");
static_assert(ConvController_EvtSysSeq + 8 == ConvController_CurrentEntry, "m_pEvtSysSeq, m_nCurrentEntry");
static_assert(ConvController_LineMatinee + 8 == ConvController_EvtSysSeq, "m_pCurrentLineMatinee, m_pEvtSysSeq");
static_assert(ConvController_NodePlayTimer + 5 * 4 == ConvController_NodeStateFlags, "m_fNodePlayTimer .. m_nNodeStateFlags");
// v0.8.0 item 23 (SFXGame_classes.h UBioConversationController.m_tInterruptInfo, SFXGame_structs.h
// FBioInterruptReplyInfo): the mid-line Paragon/Renegade prompt. bEnabled = showing, bActivated = taken.
constexpr size_t ConvController_InterruptInfo = 0x0264;
constexpr size_t InterruptInfo_ReplyListIndex = 0x0000;   // int
constexpr size_t InterruptInfo_Flags = 0x000C;
constexpr uint32_t InterruptInfo_bEnabled = 0x00000001;
constexpr uint32_t InterruptInfo_bActivated = 0x00000002;
constexpr size_t InterruptInfo_Type = 0x0010;             // byte EInterruptionType: 0 renegade, 1 paragon
// v0.4.5: the reply wheel (SFXGame_classes.h UBioSFHandler_Conversation). Wheel position ->
// reply index; -1 empty, -2/-3 investigate sub-menu navigation.
constexpr size_t ConvHandler_SlotsUsed = 0x0364;           // int[6]
constexpr int ConvHandler_SlotCount = 6;
// v0.21.19 (Investigate votes; SFXGame_classes.h UBioSFHandler_Conversation, lexdump/SFXGame.txt UpdateConversationOptions and
// SelectConversationEntry): a slot holds the reply's place in m_aCurrentReplyIndices, -3 the Investigate entry (opens the
// sub-menu), -2 its Return; m_srTextInvestigate is the entry's label
constexpr size_t ConvHandler_srTextInvestigate = 0x03A8;  // int (TLK string id)
constexpr size_t ConvHandler_srTextReturn = 0x03AC;       // int (TLK string id); v0.21.53 (DECISIONS 088492eb: Return votes)
constexpr size_t ConvHandler_Flags3E8 = 0x03E8;
constexpr uint32_t ConvHandler_bDisplayInvestigateSubMenu = 0x00000001;
constexpr uint32_t ConvHandler_bDisplayingWheel = 0x00000002;
constexpr int32_t ConvSlot_Investigate = -3, ConvSlot_Return = -2;
static_assert(ConvHandler_SlotsUsed + ConvHandler_SlotCount * 4 <= ConvHandler_srTextInvestigate, "m_nSlotsUsed[6] before m_srTextInvestigate");
static_assert(ConvHandler_srTextReturn == ConvHandler_srTextInvestigate + 4, "SFXGame_classes.h: m_srTextReturn 0x03AC follows m_srTextInvestigate");
constexpr size_t Conversation_EntryList = 0x00B8;          // TArray<FBioDialogEntryNode>
constexpr size_t Conversation_ResRefID  = 0x0168;
constexpr size_t EntryNode_Stride       = 0x006C;
constexpr size_t EntryNode_ReplyListNew = 0x0040;          // TArray<FBioDialogReplyListDetails>
constexpr size_t ReplyDetails_Stride    = 0x001C;
constexpr size_t ReplyDetails_nIndex     = 0x0010;          // reply node index (BioConversation.m_ReplyList)
constexpr size_t ReplyDetails_sParaphrase = 0x0000;        // FString (usually empty when cooked)
constexpr size_t ReplyDetails_srParaphrase = 0x0014;       // TLK string id
// v0.18.2 (P6, hub uses sorted by effect): what a conversation can change (SFXGame_structs.h FBioDialogNode, the base of
// both node kinds; SFXGame_classes.h UBioConversation, USFXSeqAct_StartAmbientConv, UBioSeqEvt_ConvNode).
constexpr size_t Conversation_ReplyList = 0x00C8;          // TArray<FBioDialogReplyNode>
constexpr size_t ReplyNode_Stride       = 0x0059;          // the SDK size, unpadded as EntryNode's 0x6C is (checked per conversation)
constexpr size_t ReplyNode_EntryList    = 0x0040;          // v0.21.227: TArray<int>, the entries a reply leads to (SDK FBioDialogReplyNode)
constexpr size_t ReplyNode_StrideAligned = 0x005C;         // v0.21.227: 0x59 padded to 4, as ME1's; its reader checks every node
static_assert(ReplyNode_StrideAligned == ((ReplyNode_Stride + 3) & ~size_t(3)), "FBioDialogReplyNode padded to 4");
constexpr size_t DialogNode_nStateTransition = 0x0024;     // plot transition (none: < 0), run by BioWorldInfo.ExecuteStateTransition
constexpr size_t DialogNode_nExportID   = 0x002C;          // a BioSeqEvt_ConvNode's m_nNodeID (Kismet run on this node)
constexpr size_t DialogNode_nScriptIndex = 0x0030;         // index into m_aScriptList (none: < 0)
constexpr size_t StartAmbientConv_Conv  = 0x0120;          // UBioConversation* (SFXSeqAct_StartConversation derives from it)
constexpr size_t ConvNodeEvt_NodeID     = 0x0128;          // UBioSeqEvt_ConvNode.m_nNodeID
constexpr size_t ConvNodeEvt_ConvResRefID = 0x012C;        // UBioSeqEvt_ConvNode.m_nConvResRefID
constexpr size_t RemoteEventAct_EventName = 0x0110;        // Engine_classes.h USeqAct_ActivateRemoteEvent.EventName (FName)
constexpr size_t RemoteEvent_EventName  = 0x0138;          // USeqEvent_RemoteEvent.EventName (FName)

// --- AI enable requester bits (SFXGame_classes.h CONST_ENABLE_AI_REQUESTED_BY_*) -----
// The game uses 1..32; 64 is unused and reserved for the co-op mod so we never clear
// a disable that the game itself requested (conversation, kismet, death...).
constexpr int32_t AIRequester_Coop = 64;

#pragma pack(push, 4)

struct FNameRaw { uint32_t Index; int32_t Number; };       // Offset:29 | Chunk:3, Number
struct FVectorRaw { float X, Y, Z; };
struct FRotatorRaw { int32_t Pitch, Yaw, Roll; };
struct FStringRaw { wchar_t* Data; int32_t Count; int32_t Max; };
struct FScriptDelegateRaw { uint8_t bytes[0x10]; };
struct TArrayRaw { void* Data; int32_t Count; int32_t Max; };
static_assert(KeyBind_Name == KeyBind_Command + sizeof(FStringRaw) && KeyBind_Flags == KeyBind_Name + sizeof(FNameRaw) &&
              KeyBind_Stride == ((KeyBind_Flags + 4 + 7) & ~static_cast<size_t>(7)), "FKeyBind layout");
// SFXGame.SFXEngine.SFXSaveDescriptor (0x25 bytes, 0x28 with padding)
struct FSaveDescriptorRaw { FStringRaw Career; FStringRaw SaveName; int32_t Index; uint8_t Type; uint8_t pad[3]; };
enum SaveGameType : uint8_t { SaveGameType_Manual = 0, SaveGameType_Quick, SaveGameType_Auto, SaveGameType_Chapter };
struct FTraceHitInfoRaw { uint8_t bytes[0x28]; };

namespace Parms {
struct GetMapName { uint32_t bIncludePrefix; FStringRaw ReturnValue; };
static_assert(offsetof(GetMapName, ReturnValue) == 0x04, "GetMapName layout");

struct ConsoleCommand { FStringRaw Command; uint32_t bWriteToLog; FStringRaw ReturnValue; };
static_assert(offsetof(ConsoleCommand, ReturnValue) == 0x14, "ConsoleCommand layout");

struct SetLocation { FVectorRaw NewLocation; uint32_t bDebugFailure; uint32_t ReturnValue; };
// v0.18.39 (L2b): BioCustomAction.GetFloorLocation (native; SDK LE3 UBioCustomAction_execGetFloorLocation_Parms)
struct GetFloorLocation { FVectorRaw vStartLocation; FVectorRaw vFloorLocation; uint32_t ReturnValue; };
static_assert(offsetof(GetFloorLocation, vFloorLocation) == 0x0C && offsetof(GetFloorLocation, ReturnValue) == 0x18, "GetFloorLocation layout");
static_assert(offsetof(SetLocation, ReturnValue) == 0x10, "SetLocation layout");
struct ActorMove { FVectorRaw Delta; uint32_t ReturnValue; };          // Actor.Move (iNative 0x10A)
static_assert(offsetof(ActorMove, ReturnValue) == 0x0C, "Actor.Move layout");

struct SetRotation { FRotatorRaw NewRotation; uint32_t ReturnValue; };
struct SetHidden { uint32_t bNewHidden; };
struct SetActive { uint32_t bActive; };   // v0.21.162: Actor.SetActive (native; Engine_f_structs.h AActor_execSetActive_Parms)
// v0.21.18: WorldInfo.ForceGarbageCollection(optional bool bFullPurge), native (Engine_classes.h AWorldInfo; lexdump/Engine.txt
// PlayerController.ClientForceGarbageCollection calls it); the probe gcnow
struct ForceGarbageCollection { uint32_t bFullPurge; };
// v0.21.19: SFXPawn_PlayerParty.ForceSquadHelmet(EHelmetStateController InController, EHelmetState InState) (two bytes)
struct ForceSquadHelmet { uint8_t InController; uint8_t InState; };
// v0.21.19: BioSFHandler_Conversation.SelectConversationEntry(BioConvWheelPositions nWheelLocation) -> bool (SFXGame_f_structs.h)
struct SelectConversationEntry { uint8_t nWheelLocation; uint8_t pad[3]; uint32_t ReturnValue; };
static_assert(offsetof(SelectConversationEntry, ReturnValue) == 4, "SelectConversationEntry parms");
static_assert(sizeof(ForceSquadHelmet) == 2, "ForceSquadHelmet parms");
static_assert(sizeof(ForceGarbageCollection) == 4, "ForceGarbageCollection parms");
// v0.21.9: SkeletalMeshComponent.AttachComponent(Component, BoneName, RelativeLocation, RelativeRotation, RelativeScale), the same
// layout as an FAttachment entry; DetachComponent(Component)
struct SkelAttachComponent { void* Component; FNameRaw BoneName; float Loc[3]; int32_t Rot[3]; float Scale[3]; };
struct SkelDetachComponent { void* Component; };
struct BoolParm { uint32_t bValue; };                                   // IgnoreMoveInput / IgnoreLookInput
struct QueueReply { int32_t nReply; uint32_t ReturnValue; };           // BioConversationController (native)
static_assert(offsetof(QueueReply, ReturnValue) == 0x04, "QueueReply layout");
// v0.4.5: wheel input (SFXGame_f_structs.h; events, so locals follow the parameter)
struct SelectEntry { int32_t nEntry; void* pConvCont; };               // BioSFHandler_Conversation.SelectEntry
static_assert(offsetof(SelectEntry, pConvCont) == 0x04, "SelectEntry layout");
struct SelectInterrupt { uint32_t bParagon; void* pConvCont; };         // BioSFHandler_Conversation.SelectInterrupt
static_assert(offsetof(SelectInterrupt, pConvCont) == 0x04, "SelectInterrupt layout");
struct BoolReturn { uint32_t ReturnValue; };
// v0.21.252: SFXLoadMovieManager.StopLoadingMovie(optional bool bDelayStopUntilGameHasRendered), native (SFXGame_f_structs.h
// USFXLoadMovieManager_execStopLoadingMovie_Parms: 0x0, ReturnValue 0x4)
struct StopLoadingMovie { uint32_t bDelayStopUntilGameHasRendered; uint32_t ReturnValue; };
static_assert(sizeof(StopLoadingMovie) == 8);
// v0.21.83: SFXGameModeManager.DisableMode(EGameModes mode, optional Name ModeSpecifier), an event (SFXGame_f_structs.h
// USFXGameModeManager_eventDisableMode_Parms: mode 0x0, ModeSpecifier 0x4; the local GameMode at 0x10, the spare bytes cover it)
struct GameModeDisable { uint8_t mode; uint8_t pad[3]; FNameRaw ModeSpecifier; uint8_t locals[0x10]; };
// v0.21.85: BioPawn.SetMeshTranslationOffset(Vector NewOffset, bool bForce), final native (SFXGame_f_structs.h
// ABioPawn_execSetMeshTranslationOffset_Parms: NewOffset 0x0, bForce 0xC)
struct SetMeshTranslationOffset { FVectorRaw NewOffset; uint32_t bForce; };
static_assert(sizeof(SetMeshTranslationOffset) == 0x10, "SetMeshTranslationOffset parms");
// v0.21.85: PrimitiveComponent.SetTranslation(Vector NewTranslation), native (Engine_f_structs.h
// UPrimitiveComponent_execSetTranslation_Parms: NewTranslation 0x0)
struct SetTranslation { FVectorRaw NewTranslation; };
static_assert(sizeof(SetTranslation) == 0xC, "SetTranslation parms");
static_assert(offsetof(GameModeDisable, ModeSpecifier) == 0x04, "DisableMode parms");
// v0.18.122: BioPlanet.OnSystemScan(Object oScanInstigator, Vector vScanOrigin) (SFXGame_f_structs.h UBioPlanet_eventOnSystemScan_Parms;
// its locals follow at 0x14, the spare bytes cover them)
struct PlanetOnSystemScan { void* oScanInstigator; FVectorRaw vScanOrigin; uint8_t locals[0x24]; };
// v0.21.2 (galaxy rule 8, the Reaper alert kept on the host): SFXSystem.SetReaperAlertLevel(float fLevel) (SFXGame.txt #47073;
// SFXGame_f_structs.h USFXSystem_execSetReaperAlertLevel_Parms: fLevel 0x0, then the locals oGalaxy, oGUI)
struct SetReaperAlertLevel { float fLevel; uint8_t locals[0x20]; };
// v0.21.14 (G1, the host lands for a pilot): BioWorldInfo.ExecuteStateTransition(int nTransition, optional int nParam) (native,
// SFXGame.txt #18050; SFXGame_f_structs.h ABioWorldInfo_execExecuteStateTransition_Parms: nTransition 0x0, nParam 0x4)
struct ExecuteStateTransition { int32_t nTransition; int32_t nParam; };
// v0.21.15 (001533: CloseUI in orbit only hides the planet panel): BioSFHandler_GalaxyMap.ExitGalaxyMap(bool bForcedExit)
// (SFXGame.txt #19464: saves the map's state and place, closes from any camera state; SFXGame_f_structs.h
// UBioSFHandler_GalaxyMap_execExitGalaxyMap_Parms: bForcedExit 0x0, then the local oPC; the spare bytes cover it)
struct ExitGalaxyMap { uint32_t bForcedExit; uint8_t locals[0x10]; };
static_assert(offsetof(ExecuteStateTransition, nParam) == 0x4 && sizeof(ExecuteStateTransition) == 0x8, "ExecuteStateTransition parms (LE3)");
// v0.21.5 (`galaxy back`, me3-qa 001347): BioCameraBehaviorGalaxy.ValidLevelTransition(bool bTransitionDown) -> bool and
// ZoomCamera(bool bTransitionDown, bool bStartAtCamera, bool bFirstStage), both native (SFXGame.txt #1950, #1956)
struct ValidLevelTransition { uint32_t bTransitionDown; uint32_t ReturnValue; };
struct ZoomCamera { uint32_t bTransitionDown; uint32_t bStartAtCamera; uint32_t bFirstStage; };
// v0.21.3: BioPlanet.SetSystemScannedState(bool bScanned), native (SFXGame.txt #13281; UBioPlanet_execSetSystemScannedState_Parms)
struct SetSystemScannedState { uint32_t bScanned; };
// v0.18.127 (galaxy step 3): SFXGAWAssetsHandler (SFXGame_f_structs.h USFXGAWAssetsHandler_execUnlockGAWAsset_Parms,
// _execUnlockGAWAssetByAssetName_Parms, _execIsGAWAssetUnlocked_Parms, _execIsGAWAssetUnlockedByName_Parms); spare bytes for locals
struct GAWUnlockById { int32_t Id; uint32_t ReturnValue; uint8_t locals[0x80]; };
struct GAWUnlockByName { FStringRaw AssetName; uint32_t ReturnValue; uint8_t locals[0x80]; };
struct GAWIsUnlockedById { int32_t Id; int32_t CurrentStrength; uint32_t ReturnValue; uint8_t locals[0x40]; };
struct GAWIsUnlockedByName { FStringRaw AssetName; int32_t CurrentStrength; uint32_t ReturnValue; uint8_t locals[0x40]; };
static_assert(offsetof(GAWUnlockByName, ReturnValue) == 0x10 && offsetof(GAWIsUnlockedByName, ReturnValue) == 0x14 &&
              offsetof(GAWIsUnlockedById, ReturnValue) == 0x08, "SFXGAWAssetsHandler parms");
static_assert(offsetof(PlanetOnSystemScan, vScanOrigin) == 0x08, "UBioPlanet_eventOnSystemScan_Parms");
struct NameReturn { FNameRaw ReturnValue; };                 // Object.GetStateName (v0.10.2)
// v0.21.211: Engine_f_structs.h / Core_f_structs.h (LE3): AActor_execSetTimer_Parms, _execClearTimer_, _execIsTimerActive_, UObject_execIsInState_
struct SetTimer { float InRate; uint32_t inbLoop; FNameRaw inTimerFunc; void* inObj; };
struct ClearTimer { FNameRaw inTimerFunc; void* inObj; };
struct IsTimerActive { FNameRaw inTimerFunc; void* inObj; uint32_t ReturnValue; uint8_t pad[0x2C]; };
struct IsInState { FNameRaw TestState; uint32_t bTestStateStack; uint32_t ReturnValue; };
static_assert(offsetof(SetTimer, inTimerFunc) == 0x08 && offsetof(SetTimer, inObj) == 0x10, "SetTimer layout");
static_assert(sizeof(ClearTimer) == 0x10 && offsetof(IsTimerActive, ReturnValue) == 0x10 && offsetof(IsInState, ReturnValue) == 0x0C, "timer and state layouts");
struct Resurrect { float PercentOfHealthRegained; uint32_t bIsInstantaneous; uint32_t ReturnValue; };   // SFXPawn_Henchman.Resurrect
static_assert(offsetof(Resurrect, ReturnValue) == 0x08, "Resurrect layout");
// v0.5.0: SFXPowerManager.AddPower / RemovePower / GetPowerByClass (SFXGame_f_structs.h)
struct PowerByClass { void* PowerClass; void* ReturnValue; };
static_assert(offsetof(PowerByClass, ReturnValue) == 0x08, "AddPower/GetPowerByClass layout");
struct RemovePower { void* PowerClass; uint32_t ReturnValue; };
// v0.6.0 medi-gel pool: BioPawn.GetInventoryResource / AdjustInventoryResource (events; they forward
// to the pawn's SFXInventoryManager). EInventoryResourceTypes: 0 credits, 1 medi-gel, 3 grenades.
struct GetInventoryResource { uint8_t eResourceType; uint8_t pad[3]; int32_t ReturnValue; };
static_assert(offsetof(GetInventoryResource, ReturnValue) == 0x04, "GetInventoryResource layout");
struct AdjustInventoryResource { uint8_t eResourceType; uint8_t pad[3]; int32_t nAmt; uint32_t bNotifyTicker; };
static_assert(offsetof(AdjustInventoryResource, bNotifyTicker) == 0x08, "AdjustInventoryResource layout");
// Plot variables: BioWorldInfo.GetGlobalVariables() -> BioGlobalVariableTable.GetBool(nIndex).
struct ObjectReturn { void* ReturnValue; };
// v0.21.41: SFXGUIMovie.HandleInputEvent (BioSFHandler_PCGalaxyMap's override, SFXGame_f_structs.h 22041: nEvent, optional fValue,
// ReturnValue; its locals follow, the spare bytes cover them). BioGuiEvents MOUSE_BUTTON_LEFT_RELEASE 52 (GalaxyHelm::OnMapInput).
struct GuiHandleInput { uint8_t nEvent; uint8_t pad[3]; float fValue; uint32_t ReturnValue; uint8_t locals[0x20]; };
static_assert(offsetof(GuiHandleInput, fValue) == 0x04 && offsetof(GuiHandleInput, ReturnValue) == 0x08, "HandleInputEvent parms");
struct PlotGetBool { int32_t nIndex; uint32_t ReturnValue; };
// Engine.Actor.Trace (native): v0.6.0 ping, crosshair hit point.
struct ActorTrace {
    FVectorRaw HitLocation; FVectorRaw HitNormal; FVectorRaw TraceEnd; FVectorRaw TraceStart;
    uint32_t bTraceActors; FVectorRaw Extent; FTraceHitInfoRaw HitInfo; int32_t ExtraTraceFlags; void* ReturnValue;
};
static_assert(offsetof(ActorTrace, TraceStart) == 0x24, "Actor.Trace layout");
static_assert(offsetof(ActorTrace, HitInfo) == 0x40, "Actor.Trace layout");
static_assert(offsetof(ActorTrace, ReturnValue) == 0x6C, "Actor.Trace layout");
static_assert(offsetof(PlotGetBool, ReturnValue) == 0x04, "GetBool layout");
static_assert(offsetof(RemovePower, ReturnValue) == 0x08, "RemovePower layout");                            // SkipNode / SelectInterruption
struct SetCollision { uint32_t bNewColActors; uint32_t bNewBlockActors; uint32_t bNewIgnoreEncroachers; };

// v0.18.34 (H1): SFXGame_f_structs.h ABioWorldInfo_execSetStreamingState_Parms
struct SetStreamingState { FNameRaw StateName; uint32_t bValue; };
static_assert(sizeof(SetStreamingState) == 0xC && offsetof(SetStreamingState, bValue) == 0x8, "SetStreamingState layout");

struct LevelStreamingStatusChanged { void* LevelObject; uint32_t bNewShouldBeLoaded; uint32_t bNewShouldBeVisible; uint32_t bNewShouldBlockOnLoad; };
static_assert(offsetof(LevelStreamingStatusChanged, bNewShouldBlockOnLoad) == 0x10, "LSSC layout");

struct GetViewTarget { void* ReturnValue; };
struct SetViewTarget { void* NewViewTarget; float BlendTime; float BlendExp; uint32_t bSkipCameraReset; uint8_t BlendFunction; uint8_t pad[3]; };
static_assert(sizeof(SetViewTarget) == 0x18, "SetViewTarget layout");

struct Possess { void* aPawn; uint32_t bVehicleTransition; };

// Walkaround body probe (Engine.Actor.Spawn / Destroy, Core.Object.DynamicLoadObject,
// SFXGame.SFXGame.SpawnNewPlayerPawn). Offsets from LExSDK LE3 *_f_structs.h.
struct ActorSpawn {
    void* SpawnClass; void* SpawnOwner; FNameRaw SpawnTag; FVectorRaw SpawnLocation; FRotatorRaw SpawnRotation;
    void* ActorTemplate; uint32_t bNoCollisionFail; uint32_t bFindSafeLocation; void* ReturnValue;
};
static_assert(offsetof(ActorSpawn, SpawnLocation) == 0x18, "Actor.Spawn layout");
static_assert(offsetof(ActorSpawn, ActorTemplate) == 0x30, "Actor.Spawn layout");
static_assert(offsetof(ActorSpawn, ReturnValue) == 0x40, "Actor.Spawn layout");
struct ActorDestroy { uint32_t ReturnValue; };
// v0.18.47 (W46-1): Pawn.StopFire (SDK LE3 APawn_execStopFire_Parms)
struct PawnStopFire { uint8_t FireModeNum; };
static_assert(sizeof(PawnStopFire) == 1, "Pawn.StopFire layout");
// v0.18.42 (L2d): Pawn.PlayDying (SDK LE3 APawn_execPlayDying_Parms); SFXPawn_SentryTurret's stops its two client effects
struct PlayDying { void* DamageType; FVectorRaw HitLoc; };   // DamageType: a UClass*
static_assert(offsetof(PlayDying, HitLoc) == 0x08, "PlayDying layout");
// v0.18.27 (PowerPets): SFXPawn_CombatDroneBase / _ProtectorDroneBase / _Decoy.SetupCasterAndReplication(Actor NewCaster) and
// SFXPawn_SentryTurret.SetupCasterAndReplication(Actor NewCaster, int CasterPowerCustomAction) (SFXPower_* dumps); ProcessEvent
// copies only the function's own parameter size, so the one struct serves both
struct PetSetupCaster { void* NewCaster; int32_t CasterPowerCustomAction; uint32_t pad; };
static_assert(sizeof(PetSetupCaster) == 0x10, "PetSetupCaster layout");
struct ForceActivateInput { int32_t InputIdx; };   // v0.15.0: SequenceOp.ForceActivateInput (native)
struct FinishAnimControl { void* InInterpGroup; };   // v0.18.6 (T3): BioPawn.FinishAnimControl (event; None = any group)
struct BeginAnimControl { void* InInterpGroup; };    // v0.18.58 (X2 probe matswap): BioPawn/SFXStuntActor.BeginAnimControl (event)
struct BlackScreenHide { uint32_t bWithFade; float FadeTime; };   // v0.18.18 (N3): BioSFHandler_BlackScreen.Hide (native)
static_assert(sizeof(BlackScreenHide) == 0x08, "BlackScreen Hide layout (LExSDK LE3 SFXGame_f_structs.h)");
// v0.18.31 (D2): SFXGUIInteraction.ShowBlackScreen (event; GetMovie makes the handler if there is none)
struct ShowBlackScreen { void* oPlayerController; uint32_t bWithFade; float FadeTime; };
static_assert(offsetof(ShowBlackScreen, bWithFade) == 0x08 && sizeof(ShowBlackScreen) == 0x10, "ShowBlackScreen layout (LExSDK LE3 SFXGame_f_structs.h)");
struct TryUse { void* Selection; uint32_t ReturnValue; };   // v0.18.28 (A4): BioPlayerController.TryUse
static_assert(offsetof(TryUse, ReturnValue) == 0x08, "TryUse layout (LExSDK LE3 SFXGame_f_structs.h)");
// v0.18.28 (A1): PlayerController.ClientSetCameraFade (event)
struct ClientSetCameraFade { uint32_t bEnableFading; uint8_t FadeColor[4]; float FadeAlpha[2]; float FadeTime; };
static_assert(offsetof(ClientSetCameraFade, FadeAlpha) == 0x08 && offsetof(ClientSetCameraFade, FadeTime) == 0x10 &&
              sizeof(ClientSetCameraFade) == 0x14, "ClientSetCameraFade layout (LExSDK LE3 Engine_f_structs.h)");
struct SetAnimTreeTemplate { void* NewTemplate; };   // v0.18.17 (M5.2): SkeletalMeshComponent.SetAnimTreeTemplate (native)
static_assert(sizeof(SetAnimTreeTemplate) == 0x08, "SetAnimTreeTemplate layout (LExSDK LE3 Engine_f_structs.h)");
// v0.18.6 (T7.4): Engine_f_structs.h AActor_execPlaySound_Parms; SFXGame_f_structs.h BioPlayerController.QueueDamageIndicator
struct PlaySound { void* InSoundCue; uint32_t bNotReplicated; uint32_t bNoRepToOwner; uint32_t bStopWhenOwnerDestroyed; FVectorRaw SoundLocation; uint32_t bNoRepToRelevant; };
static_assert(offsetof(PlaySound, SoundLocation) == 0x14 && sizeof(PlaySound) == 0x24, "PlaySound layout");
struct QueueDamageIndicator { void* oPawn; };
// v0.18.6 (T7.2): SFXPowerCustomAction.ClientDoPowerSubsequentImpact(oActor, optional CustomActionReactionType, Duration,
// ImpactCount, Delay, DoCallback); SFXModule_GameEffectManager.RemoveEffectsByType(EffectClass)
struct ClientDoPowerSubsequentImpact { void* oActor; int32_t CustomActionReactionType; float Duration; int32_t ImpactCount; float Delay; uint32_t DoCallback; };
static_assert(offsetof(ClientDoPowerSubsequentImpact, ImpactCount) == 0x10 && sizeof(ClientDoPowerSubsequentImpact) == 0x1C, "ClientDoPowerSubsequentImpact layout");
// v0.18.10 (WORKLIST_2026-10-23 B1): SFXPowerCustomAction.GetSaveGamePowerState (script, final): Tech Armor / Barrier
// set it to 1 when their armour goes on and 0 when it ends (SFXEngine player variable "<Tag><Class>", single player only)
struct GetSaveGamePowerState { int32_t ReturnValue; };
struct SetSharedCooldown { float fCooldown; };                 // v0.18.15 (L8.3): SFXPowerManager.SetSharedCooldown (SDK LE3)
// v0.18.103 (6 Nov session report problem 10, the pad's power wheel stopped casting): SFXGame_f_structs.h
// SFXPowerManager.GetSharedCooldown / IsInForcedCooldown (script returns; locals not passed) and
// SFXPowerCustomAction.CanUsePower(oTarget) (oTarget 0x00, ReturnValue 0x08)
struct GetSharedCooldown { float ReturnValue; };
struct IsInForcedCooldown { uint32_t ReturnValue; };
struct CanUsePower { void* oTarget; uint32_t ReturnValue; };
static_assert(offsetof(CanUsePower, ReturnValue) == 0x08, "SFXPowerCustomAction.CanUsePower layout");
// RvrClientEffectManager.StartOnTarget(pEffect, out RvrClientEffectTarget oTarget, optional pOwner) -> FGuid and
// PlayAtLocation(pEffect, vLocation, optional vNormal, vParams, pOwner) (SFXGame_f_structs.h); RvrClientEffectTarget is 0x7C
struct ClientEffectTarget { uint32_t Id[4]; FVectorRaw HitLocation, RefinedHitLocation, RefinedRayDir, HitNormal, RayDir, SpawnValue;
                            void* Instigator; void* HitActor; FNameRaw HitBone; void* HitMaterial; uint32_t bHasRefinedHitLocation; };
static_assert(offsetof(ClientEffectTarget, SpawnValue) == 0x4C && offsetof(ClientEffectTarget, Instigator) == 0x58 &&
              offsetof(ClientEffectTarget, HitBone) == 0x68 && sizeof(ClientEffectTarget) == 0x7C, "RvrClientEffectTarget layout");
struct ClientEffectStartOnTarget { void* pEffect; ClientEffectTarget oTarget; void* pOwner; uint32_t ReturnValue[4]; };
static_assert(offsetof(ClientEffectStartOnTarget, pOwner) == 0x84 && offsetof(ClientEffectStartOnTarget, ReturnValue) == 0x8C, "StartOnTarget parms");
struct ClientEffectPlay { void* pEffect; void* pInstigator; FVectorRaw vParams; };   // v0.18.10 (B6): RvrClientEffectManager.Play
static_assert(sizeof(ClientEffectPlay) == 0x1C, "RvrClientEffectManager.Play parms");
struct ClientEffectPlayAtLocation { void* pEffect; FVectorRaw vLocation, vNormal, vParams; void* pOwner; };
static_assert(offsetof(ClientEffectPlayAtLocation, pOwner) == 0x2C, "PlayAtLocation parms");
struct ObjectParm { void* Object; };
// v0.18.6 (T7.5): SFXGame_f_structs.h ABioPawn_execRequestReaction_Parms (pack 4: instigatedBy at 4); EReactionTypes
struct RequestReaction { uint8_t ReactionType; uint8_t pad[3]; void* instigatedBy; FVectorRaw Momentum; uint8_t HitInfo[0x28]; uint32_t ReturnValue; uint8_t locals[0x14]; };
static_assert(offsetof(RequestReaction, instigatedBy) == 0x04 && offsetof(RequestReaction, HitInfo) == 0x18 && offsetof(RequestReaction, ReturnValue) == 0x40, "RequestReaction layout");
constexpr uint8_t kReactionLight = 0, kReactionShieldBreach = 5;
// v0.18.6 (T7.5): SFXGame_structs.h FSFXHUDTargetInfo (SFXSFHandler_HUD.UpdateTargetStatusDisplay's out parm): sName,
// sStatus, then FSFXHUDResistances { fHealthPct, fArmourPct, fBioticPct, fShieldPct, bHasShield 0x1 | bHasArmour 0x2 | bHasBiotic 0x4 }
constexpr size_t HudTarget_HealthPct = 0x20, HudTarget_ArmourPct = 0x24, HudTarget_BioticPct = 0x28, HudTarget_ShieldPct = 0x2C, HudTarget_ResFlags = 0x30;
constexpr uint32_t HudTarget_bHasShield = 0x1, HudTarget_bHasArmour = 0x2, HudTarget_bHasBiotic = 0x4;
static_assert(HudTarget_HealthPct == 2 * sizeof(FStringRaw), "the resistances follow the two strings");
// v0.18.10 (WORKLIST_2026-10-23 B2): the rest of FSFXHUDTargetInfo (0x3C), the event's parms, TargetChanged's parms, and
// SFXSFHandler_HUD.m_pCurrentTarget (SFXGame_classes.h 0x0700; UpdateTargetStatusVisibility hides the bar while it is None)
constexpr uint32_t HudTarget_bHasHealth = 0x8;
constexpr size_t HudTarget_Bits = 0x38;
constexpr uint32_t HudTarget_bInteractive = 0x1, HudTarget_bHostile = 0x2, HudTarget_bInRange = 0x4;
struct HudTargetDisplay { FStringRaw sName; FStringRaw sStatus; float fHealthPct, fArmourPct, fBioticPct, fShieldPct; uint32_t resFlags;
                          int32_t nStatusFlags; uint32_t bits; uint32_t bBarsVisible; };
static_assert(offsetof(HudTargetDisplay, fHealthPct) == HudTarget_HealthPct && offsetof(HudTargetDisplay, resFlags) == HudTarget_ResFlags &&
              offsetof(HudTargetDisplay, bits) == HudTarget_Bits && sizeof(HudTargetDisplay) == 0x40, "UpdateTargetStatusDisplay parms");
struct HudTargetChanged { void* pOldTarget; void* pNewTarget; void* oPawn; };
// v0.18.11 (WORKLIST_2026-10-23b F4): SFXSFHandler_HUD.UpdateResistanceDisplay's parms (SFXGame_f_structs.h
// USFXSFHandler_HUD_eventUpdateResistanceDisplay_Parms): oResistValues (FSFXHUDResistances) at 0
constexpr size_t HudResist_HealthPct = 0x00, HudResist_ShieldPct = 0x0C, HudResist_Flags = 0x10;
static_assert(HudTarget_HealthPct + HudResist_ShieldPct == HudTarget_ShieldPct && HudTarget_HealthPct + HudResist_Flags == HudTarget_ResFlags,
              "FSFXHUDResistances as in the target info");
// v0.17.0 (P2.5): AActor_execSetBase_Parms (NewBase, optional NewFloor, SkelComp, AttachName) and SetPhysics(byte).
struct SetBase { void* NewBase; FVectorRaw NewFloor; void* SkelComp; FNameRaw AttachName; };
struct DoorOnUse { void* User; };   // v0.18.0: SFXDoor.OnUse(Actor User) (ASFXDoor_execOnUse_Parms; UseMod is a local)
struct DoorInstant { uint32_t bInstant; uint32_t ReturnValue; };   // v0.18.15 (L12.3): SFXDoor.OpenDoor / CloseDoor (ASFXDoor_execOpenDoor_Parms)
static_assert(offsetof(SetBase, NewFloor) == 0x08 && offsetof(SetBase, SkelComp) == 0x14 && offsetof(SetBase, AttachName) == 0x1C, "SetBase layout (LE3)");
struct SetPhysics { uint8_t newPhysics; uint8_t pad[3]; };
// v0.17.0 (P4.5): AFracturedStaticMeshActor_eventTakeDamage_Parms (HitLocation 0x0C, Momentum 0x18) and
// _eventBreakOffPartsInRadius_Parms.
constexpr size_t FsmaTakeDamage_EventInstigator = 0x0004;   // v0.18.73 (O3): AController* (packed after the float Damage)
constexpr size_t FsmaTakeDamage_HitLocation = 0x000C;
constexpr size_t FsmaTakeDamage_Momentum = 0x0018;
struct BreakOffPartsInRadius { FVectorRaw Origin; float Radius; float RBStrength; uint32_t bWantPhysChunksAndParticles; };
static_assert(sizeof(BreakOffPartsInRadius) == 0x18, "BreakOffPartsInRadius layout (LE3)");
// USFXSFHandler_PCPowerWheel_execNewSetQuickSlotPower_Parms (v0.17.0, P6).
struct NewSetQuickSlotPower { int32_t nSlot; int32_t nDraggingIconID; uint32_t bDraggingPower; uint32_t bSilently; };
static_assert(sizeof(NewSetQuickSlotPower) == 0x10, "NewSetQuickSlotPower layout (LE3)");
// ASFXInventoryManager_execAddWeaponDynamicLights_Parms (oLight, optional oAmbientLight, optional CE_WeaponEffect: 8 bytes per the SDK).
struct AddWeaponDynamicLights { void* oLight; void* oAmbientLight; void* CE_WeaponEffect; };
static_assert(sizeof(AddWeaponDynamicLights) == 0x18, "AddWeaponDynamicLights layout (LE3)");
static_assert(sizeof(ForceActivateInput) == 4, "USequenceOp_execForceActivateInput_Parms");
struct EnqueueExistingMorphHead { void* InMorphHead; };   // SFXPawn_Player (v0.7.0 Shepard copy)
struct AddAnimSet { void* Set; };                         // BioPawn.AddAnimSet (native, v0.13.0 Shepard copy locomotion)
struct WeaponAddAmmo { int32_t Amount; int32_t ReturnValue; };   // SFXWeapon.AddAmmo (v0.13.0 client ammo crates)
// v0.13.0 (stage 9 §3) loadouts.
struct CanHenchmanUseWeaponGroup { FNameRaw HenchTag; uint8_t WeaponGroup; uint8_t pad[3]; uint32_t ReturnValue; };   // static
static_assert(offsetof(CanHenchmanUseWeaponGroup, ReturnValue) == 0x0C, "CanHenchmanUseWeaponGroup layout");
struct FindWeaponClass { FNameRaw WeaponClassName; void* ReturnValue; };   // static, SFXPlayerSquadLoadoutData
static_assert(offsetof(FindWeaponClass, ReturnValue) == 0x08, "FindWeaponClass layout");
struct GetPlayerVariable { FNameRaw VariableName; int32_t ReturnValue; };  // SFXEngine (native)
static_assert(offsetof(GetPlayerVariable, ReturnValue) == 0x08, "GetPlayerVariable layout");
struct CreateWeapons { void* ChkLoadout; uint32_t bForceFromEngineLoadout; };   // SFXPawn_Henchman (reads the engine records)
// v0.14.0 (store purchases).
struct SetPlayerVariable { FNameRaw VariableName; int32_t VariableValue; };              // SFXEngine (native)
struct CheckConditional { int32_t nConditional; int32_t nParam; uint32_t ReturnValue; };  // BioWorldInfo (native)
struct LoadClassByString { FStringRaw ClassName; void* ReturnValue; };   // static SFXWeapon.LoadWeaponClass / SFXWeaponMod.LoadModClass
static_assert(offsetof(LoadClassByString, ReturnValue) == 0x10, "LoadWeaponClass layout");
struct WeaponUpgrade { void* Player; void* WeaponClass; uint32_t bNoNotification; uint32_t bIsMultiplayer; uint32_t bDoesNotCountasNGPFound; uint32_t bUnlockOnly; uint32_t ReturnValue; };   // static SFXWeapon.Upgrade
static_assert(offsetof(WeaponUpgrade, ReturnValue) == 0x20, "SFXWeapon.Upgrade layout");
struct ModUpgrade { void* Instigator; uint32_t bNoNotification; uint32_t ReturnValue; };   // static SFXWeaponMod.Upgrade
static_assert(offsetof(ModUpgrade, ReturnValue) == 0x0C, "SFXWeaponMod.Upgrade layout");
struct WeaponGetInt { int32_t ReturnValue; };                    // SFXWeapon.GetMagazineSize
struct WeaponGetMaxSpare { uint32_t bIgnoreCurrentMag; int32_t ReturnValue; };   // SFXWeapon.GetMaxSpareAmmo
struct GetBoneName { int32_t BoneIndex; FNameRaw ReturnValue; };   // SkeletalMeshComponent (v0.18.65)
static_assert(offsetof(GetBoneName, ReturnValue) == 0x04, "GetBoneName layout");
struct SetParentAnimComponent { void* NewParentAnimComp; };   // SkeletalMeshComponent (v0.18.63 probe meshas follow)
struct SetSkeletalMesh { void* NewMesh; uint32_t bKeepSpaceBases; uint32_t InbAlwaysUseInstanceWeights; };   // SkeletalMeshComponent
static_assert(sizeof(SetSkeletalMesh) == 0x10, "SetSkeletalMesh layout");
struct SetMaterial { int32_t ElementIndex; void* Material; };   // MeshComponent
static_assert(offsetof(SetMaterial, Material) == 0x04, "SetMaterial layout (pack 4)");
struct RemoveNamedMessageBox { FNameRaw nmName; void* pPlayerController; };   // v0.18.4 (S5): SFXGUIInteraction (native)
struct CheatSetPlayerVariable { FStringRaw PlayerVariable; int32_t Value; };      // v0.18.4 (S5): BioCheatManagerNonNative exec
struct UsedBy { void* User; };                            // SFXTreasureUseModule.OnUsed / SFXDroppedPickup.Used (v0.8.0)
struct EvolvePower { uint8_t choice; uint8_t pad[3]; };       // SFXPowerCustomActionBase.EvolvePower(EEvolveChoice) (v0.10.0)
struct SetCoverByte { uint8_t Value; uint8_t pad[3]; };       // BioPawn.SetCoverType / SetCoverAction (v0.10.0)
struct InitializeHenchman { int32_t DesiredLevel; };            // SFXPawn_Henchman (v0.10.3 armhench)
// v0.10.3 cover link path (BioPawn.PlayerCoverAcquired does SetCoverInfo + SetCoverAction + CurrentLink.Claim).
struct GetSlotLocation { int32_t SlotIdx; uint32_t bForceUseOffset; FVectorRaw ReturnValue; };   // CoverLink (native)
static_assert(offsetof(GetSlotLocation, ReturnValue) == 0x08, "GetSlotLocation layout");
struct SetCoverInfoFromLocation { void* Link; int32_t SlotIdx; };                                 // BioPawn
static_assert(offsetof(SetCoverInfoFromLocation, SlotIdx) == 0x08, "SetCoverInfoFromLocation layout");
struct CoverLinkClaim { void* NewClaim; int32_t SlotIdx; uint32_t ReturnValue; };                 // CoverLink.Claim (event)
static_assert(offsetof(CoverLinkClaim, ReturnValue) == 0x0C, "CoverLinkClaim layout");
struct ChangeLookAtTarget { void* Target; uint8_t eTransition; uint8_t pad[3]; int32_t nRank; };   // SFXModule_LookAt.ChangeTarget (v0.10.0)
static_assert(offsetof(ChangeLookAtTarget, eTransition) == 0x08 && offsetof(ChangeLookAtTarget, nRank) == 0x0C, "ChangeLookAtTarget layout");
struct StartPowerCustomAction { int32_t PowerCustomAction; void* Target; FVectorRaw TargetLocation; uint32_t bForced; uint32_t ReturnValue; };
static_assert(offsetof(StartPowerCustomAction, TargetLocation) == 0x0C && offsetof(StartPowerCustomAction, ReturnValue) == 0x1C, "StartPowerCustomAction layout");
// v0.8.0 item 27: BioPawn.StartCustomAction(NewAction, optional Sync, optional bForced, optional PowerCustomAction)
// (an event; pack 4) and the native GetCurrentCustomAction(out pAction).
struct StartCustomAction { int32_t NewAction; void* Sync; uint32_t bForced; int32_t PowerCustomAction; uint32_t ReturnValue; };
// v0.18.0 (P4.3): NavigationPoint.GetReachSpecTo(Nav, optional SpecClass)
struct GetReachSpecTo { void* Nav; void* SpecClass; void* ReturnValue; };
static_assert(offsetof(GetReachSpecTo, ReturnValue) == 0x10, "GetReachSpecTo layout");
static_assert(offsetof(StartCustomAction, Sync) == 0x04 && offsetof(StartCustomAction, ReturnValue) == 0x14, "StartCustomAction layout");
struct GetCurrentCustomAction { void* pAction; uint32_t ReturnValue; };
// v0.18.4 D1: SFXPowerCustomAction.PlayImpactEffects(oImpacted, ImpactLocation, ImpactNormal) (+ local oPawn at 0x20) and
// BioPawn.ClientPlayAnimatedReaction(CustomActionType, optional HitLocation, HitNormal, BoneIndex, DamageType, RandomRoll)
// (+ local CurrentAction at 0x2C; frame room kept).
// SFXPowerCustomAction.ReleaseProjectilePower() -> projectile (+ locals to 0x50); SFXPowerCustomAction_GrenadeBase
// (SFXGameContent_f_structs.h) GetGrenadeCount() (+ local oInventory) / AdjustGrenadeCount(Amount).
struct ReleaseProjectilePower { void* ReturnValue; uint8_t locals[0x48]; };
struct GrenadeCount { int32_t ReturnValue; uint8_t locals[0x0C]; };
struct AdjustGrenadeCount { int32_t Amount; };
// v0.18.5 squad menu: SFXWeapon.GetPrettyName(Level) / GetShortDescription() / GetGeneralDescription(); SFXWeaponMod
// LoadModClass(name) / IsUnlocked(out level) / GetModName(level, bShort) / GetModDescription(level) / GetMaxRank();
// SFXEngine.QueryPlayerVariables(out names, search) / GetSeekFreeObject(name, class); BioGlobalVariableTable
// Set/GetIntByName; BioWorldInfo.CheckConditional / GetGlobalVariables; SFXPowerManager.AddPower / RemovePower;
// SFXPowerCustomActionBase.GetDescription(rank, out text). Locals after the parameters get frame room.
struct WeaponPrettyName { int32_t Level; FStringRaw ReturnValue; uint8_t locals[0x10]; };
static_assert(offsetof(WeaponPrettyName, ReturnValue) == 0x04, "GetPrettyName layout");
struct StringReturn { FStringRaw ReturnValue; uint8_t locals[0x20]; };
struct LoadModClass { FStringRaw ModClassName; void* ReturnValue; };
static_assert(offsetof(LoadModClass, ReturnValue) == 0x10, "LoadModClass layout");
struct ModIsUnlocked { int32_t nUnlockLevel; uint32_t ReturnValue; uint8_t locals[0x08]; };
struct ModName { int32_t nLevel; uint32_t bShortForm; FStringRaw ReturnValue; uint8_t locals[0x30]; };
static_assert(offsetof(ModName, ReturnValue) == 0x08, "GetModName layout");
struct ModDescription { int32_t nLevel; FStringRaw ReturnValue; uint8_t locals[0x30]; };
static_assert(offsetof(ModDescription, ReturnValue) == 0x04, "GetModDescription layout");
struct IntResult { int32_t ReturnValue; uint8_t locals[0x0C]; };
struct QueryPlayerVariables { TArrayRaw VariableNames; FStringRaw SearchText; };   // VariableNames: TArray<FName>
static_assert(offsetof(QueryPlayerVariables, SearchText) == 0x10, "QueryPlayerVariables layout");
struct AddPower { void* PowerClass; void* ReturnValue; uint8_t locals[0x28]; };
static_assert(offsetof(AddPower, ReturnValue) == 0x08, "AddPower layout");
struct GetSeekFreeObject { FStringRaw ObjectName; void* ObjectClass; void* ReturnValue; };
static_assert(offsetof(GetSeekFreeObject, ObjectClass) == 0x10 && offsetof(GetSeekFreeObject, ReturnValue) == 0x18, "GetSeekFreeObject layout");
struct ToggleWeaponMod { FStringRaw WeaponName; FStringRaw modName; uint8_t locals[0x90]; };   // BioCheatManager.ToggleWeaponMod (exec)
static_assert(offsetof(ToggleWeaponMod, modName) == 0x10, "ToggleWeaponMod layout");
struct PowerDescription { int32_t nRankIndex; FStringRaw sDescription; uint32_t ReturnValue; };
struct ParsedString { int32_t srValue; int32_t nRankIndex; FStringRaw sOutput; uint32_t ReturnValue; };   // SFXPowerCustomActionBase (native)
static_assert(offsetof(ParsedString, sOutput) == 0x08 && offsetof(ParsedString, ReturnValue) == 0x18, "GetParsedString layout");
static_assert(offsetof(PowerDescription, sDescription) == 0x04 && offsetof(PowerDescription, ReturnValue) == 0x14, "GetDescription layout");
struct PlayImpactEffects { void* oImpacted; FVectorRaw ImpactLocation; FVectorRaw ImpactNormal; void* localPawn; };
static_assert(offsetof(PlayImpactEffects, ImpactLocation) == 0x08 && offsetof(PlayImpactEffects, ImpactNormal) == 0x14 &&
              offsetof(PlayImpactEffects, localPawn) == 0x20, "PlayImpactEffects layout");
struct ClientPlayAnimatedReaction { int32_t CustomActionType; FVectorRaw HitLocation; FVectorRaw HitNormal; int32_t BoneIndex; void* DamageType; uint8_t RandomRoll; uint8_t pad[3]; uint8_t locals[0x10]; };
static_assert(offsetof(ClientPlayAnimatedReaction, HitNormal) == 0x10 && offsetof(ClientPlayAnimatedReaction, BoneIndex) == 0x1C &&
              offsetof(ClientPlayAnimatedReaction, DamageType) == 0x20 && offsetof(ClientPlayAnimatedReaction, RandomRoll) == 0x28, "ClientPlayAnimatedReaction layout");
// v0.8.0 item 30: BioBaseSquad.AddMember(Pawn, optional bCheckPlaypens) (event).
struct SquadAddMember { void* Pawn; uint32_t bCheckPlaypens; int32_t ReturnValue; };
static_assert(offsetof(SquadAddMember, ReturnValue) == 0x0C, "AddMember layout");
static_assert(offsetof(GetCurrentCustomAction, ReturnValue) == 0x08, "GetCurrentCustomAction layout");
struct VehicleDriverLeave { uint32_t bForceLeave; uint32_t ReturnValue; };   // Engine.Vehicle.DriverLeave (v0.21.265)
// v0.21.272: Pawn.IsHostile(Pawn), Pawn.IsValidTargetFor(Controller), BioPlayerController.IsCombatTargetable(Actor): one object in, a bool out
struct AskAboutActor { void* pActor; uint32_t ReturnValue; };
static_assert(offsetof(AskAboutActor, ReturnValue) == 0x08, "AskAboutActor layout");
struct SetTeam { int32_t inTeamIdx; };   // AIController.SetTeam (v0.21.274)
struct SetTargetable { uint32_t bTargetable; uint32_t bSetTargetSave; };   // SFXTreasureUseModule (v0.8.0); SFXSelectionModule.SetTargetable/SetCombatTargetable (v0.18.0)
// v0.8.0 item 31: SFXGRI.TriggerVocalizationEvent (SFXGame_f_structs.h; pack 4, pointer at +4). Optional
// parameters arrive as written through ProcessEvent, so fChanceToPlayModifier must be set (1.0).
struct TriggerVocalization { uint8_t VocalizationID; uint8_t pad[3]; void* instigatedBy; void* Recipient; float Delay; float fChanceToPlayModifier; uint32_t bReplicated; };
static_assert(offsetof(TriggerVocalization, instigatedBy) == 0x04, "TriggerVocalizationEvent layout");
static_assert(offsetof(TriggerVocalization, bReplicated) == 0x1C, "TriggerVocalizationEvent layout");
// v0.7.0 item 22 probe: BioGlobalVariableTable.Get/SetBoolByName(Name, bool).
struct PlotSetBoolByName { FNameRaw nmLabel; uint32_t bValue; };
static_assert(sizeof(PlotSetBoolByName) == 0x0C, "SetBoolByName layout");
struct PlotGetBoolByName { FNameRaw nmLabel; uint32_t ReturnValue; };
// v0.18.2 (P8): BioGlobalVariableTable.GetIntByName / SetIntByName; SFXGUIInteraction.ShowPartySelect;
// SFXGUI_TeamSelect.ExSelectParty / ExSelectAppearance (called from Flash) (SFXGame_f_structs.h).
struct PlotGetIntByName { FNameRaw nmLabel; int32_t ReturnValue; };
static_assert(offsetof(PlotGetIntByName, ReturnValue) == 0x08, "GetIntByName layout");
struct PlotSetIntByName { FNameRaw nmLabel; int32_t nValue; };
static_assert(sizeof(PlotSetIntByName) == 0x0C, "SetIntByName layout");
struct ShowPartySelect { void* oPlayerController; void* ReturnValue; };
static_assert(offsetof(ShowPartySelect, ReturnValue) == 0x08, "ShowPartySelect layout");
struct ExSelectParty { int32_t HenchId1; int32_t HenchId2; };
static_assert(sizeof(ExSelectParty) == 0x08, "ExSelectParty layout");
struct ExSelectAppearance { int32_t HenchId; int32_t AppearanceId; };
static_assert(sizeof(ExSelectAppearance) == 0x08, "ExSelectAppearance layout");
struct LoadPackageParms { FStringRaw PackageName; };   // v0.18.2 (Y5): static native SFXGame.LoadPackage (ASFXGame_execLoadPackage_Parms)
static_assert(sizeof(LoadPackageParms) == 0x10, "LoadPackage layout");
struct FinalizeParty { uint32_t bAPressed; int32_t nContext; };   // the confirm box's answer (bAPressed: Accept)
static_assert(offsetof(FinalizeParty, nContext) == 0x04, "FinalizeParty layout");
// v0.9.0 (5.3): BioGlobalVariableTable setters/getters by index.
struct PlotSetBool { int32_t nIndex; uint32_t bValue; uint32_t bEvaluateAchievement; uint32_t bSkipAllAdditionalProcessing; };   // v0.14.0: + the 4th parm (ProcessEvent copies all 16 bytes)
struct PlotSetInt { int32_t nIndex; int32_t nValue; uint32_t bSkipAllAdditionalProcessing; };
struct PlotSetFloat { int32_t nIndex; float fValue; uint32_t bSkipAllAdditionalProcessing; };
struct PlotGetInt { int32_t nIndex; int32_t ReturnValue; };
struct PlotGetFloat { int32_t nIndex; float ReturnValue; };
static_assert(sizeof(PlotSetBool) == 16 && sizeof(PlotSetInt) == 12 && sizeof(PlotGetFloat) == 8, "plot parm layouts");
static_assert(offsetof(PlotGetBoolByName, ReturnValue) == 0x08, "GetBoolByName layout");
struct DynamicLoadObject { FStringRaw ObjectName; void* ObjectClass; uint32_t MayFail; void* ReturnValue; };
static_assert(offsetof(DynamicLoadObject, ReturnValue) == 0x1C, "DynamicLoadObject layout");
struct SpawnNewPlayerPawn {
    uint32_t bCombatPawn; uint32_t bInjuredPawn; uint32_t bUseCasualAppearance; int32_t ForcedCasualID;
    uint32_t bCreateAndShowWeapons; void* PC; FVectorRaw SpawnLocation; FRotatorRaw SpawnRotation; void* ReturnValue;
};
static_assert(offsetof(SpawnNewPlayerPawn, PC) == 0x14, "SpawnNewPlayerPawn layout");
static_assert(offsetof(SpawnNewPlayerPawn, ReturnValue) == 0x34, "SpawnNewPlayerPawn layout");
struct EnableAI { uint32_t bEnable; int32_t nRequestedBy; uint32_t ReturnValue; };
static_assert(offsetof(EnableAI, ReturnValue) == 0x08, "EnableAI layout");

struct SquadOrderUsePower {
    FNameRaw nmPower; void* pPawn; int32_t nQueue; uint32_t bShowIndicator; void* pDesiredSelectionTarget;
    uint8_t eInputMethod; uint8_t pad[3]; void* pDesiredTarget; FVectorRaw vDesiredTargetLocation; uint32_t ReturnValue;
};
static_assert(offsetof(SquadOrderUsePower, pPawn) == 0x08, "SquadOrderUsePower layout");
static_assert(offsetof(SquadOrderUsePower, pDesiredTarget) == 0x24, "SquadOrderUsePower layout");
static_assert(offsetof(SquadOrderUsePower, vDesiredTargetLocation) == 0x2C, "SquadOrderUsePower layout");
static_assert(offsetof(SquadOrderUsePower, ReturnValue) == 0x38, "SquadOrderUsePower layout");

struct UsePowerOnTarget { FNameRaw nmPowerToUse; void* oTarget; FScriptDelegateRaw PowerDelegate; uint32_t bIgnoreSuppression; };
static_assert(offsetof(UsePowerOnTarget, bIgnoreSuppression) == 0x20, "UsePowerOnTarget layout");

struct FloatReturn { float ReturnValue; };
struct PtrReturn { void* ReturnValue; };
struct SetCurrentHealth { float NewHealth; uint32_t bRecomputeHealthSegment; };
struct InitializeMaxHealth { float Value; };   // v0.6.0: SFXModule_DamageNativeBase (sets MaxHealth.X/Y/Value, fills health)
// v0.7.0: BioPawn.FlashLocationUpdated(InWeapon, InFlashLocation, bViaReplication): the remote-shooter
// path (WeaponFired -> SFXWeapon.PlayFireEffects + CalcRemoteImpactEffects); cosmetic only.
struct FlashLocationUpdated { void* InWeapon; FVectorRaw InFlashLocation; uint32_t bViaReplication; };
static_assert(offsetof(FlashLocationUpdated, bViaReplication) == 0x14, "FlashLocationUpdated layout");
struct SetZoomed { uint32_t bState; };                              // SFXWeapon.SetZoomed (v0.7.0)
struct UpdateAimOffset { float PctX, PctY; float DeltaTime; };      // BioPawn.UpdateAimOffset(Vector2D, float), native
static_assert(offsetof(UpdateAimOffset, DeltaTime) == 0x08, "UpdateAimOffset layout");
struct SetCurrentShields { float NewCurrentShields; };

struct TakeDamage {
    float DamageAmount; void* EventInstigator; FVectorRaw HitLocation; FVectorRaw Momentum;
    void* DamageType; FTraceHitInfoRaw HitInfo; void* DamageCauser;
};
static_assert(offsetof(TakeDamage, EventInstigator) == 0x04, "TakeDamage layout");
static_assert(offsetof(TakeDamage, DamageType) == 0x24, "TakeDamage layout");
static_assert(offsetof(TakeDamage, DamageCauser) == 0x54, "TakeDamage layout");

struct Died { void* Killer; void* DamageType; FVectorRaw HitLocation; uint32_t ReturnValue; };
static_assert(offsetof(Died, ReturnValue) == 0x1C, "Died layout");

struct SetDoorState { uint8_t ToState; uint8_t pad[3]; void* User; uint32_t bInstantTransition; };
static_assert(offsetof(SetDoorState, User) == 0x04, "SetDoorState layout");
static_assert(offsetof(SetDoorState, bInstantTransition) == 0x0C, "SetDoorState layout");

struct GetSimpleString { int32_t StrRef; uint32_t bParse; FStringRaw ReturnValue; };
static_assert(offsetof(GetSimpleString, ReturnValue) == 0x08, "GetSimpleString layout");
// v0.18.17 (M7): SFXGUIMovie.GetUIString (static native), what the game's own squad screen names rank options with
struct GetUIString { int32_t sr; uint32_t bParse; FStringRaw ReturnValue; };
static_assert(offsetof(GetUIString, bParse) == 0x04 && offsetof(GetUIString, ReturnValue) == 0x08, "GetUIString layout (LExSDK LE3 SFXGame_f_structs.h)");

struct FireMode { uint8_t FireModeNum; };

struct PlayCustomAnim {
    FNameRaw AnimName; float Rate; float BlendInTime; float BlendOutTime; uint32_t bLooping; uint32_t bOverride;
    float StartTime; float ReturnValue;
};
static_assert(offsetof(PlayCustomAnim, Rate) == 0x08, "PlayCustomAnim layout");
static_assert(offsetof(PlayCustomAnim, ReturnValue) == 0x20, "PlayCustomAnim layout");
struct StopCustomAnim { float BlendOutTime; };
struct AnimSeqSetAnim { FNameRaw Sequence; };
struct AnimSeqPlayAnim { uint32_t bLoop; float InRate; float StartTime; };
struct AnimSeqSetPosition { float NewTime; uint32_t bFireNotifies; };   // AnimNodeSequence.SetPosition (v0.18.66)
static_assert(sizeof(AnimSeqPlayAnim) == 0x0C, "AnimNodeSequence.PlayAnim layout");
struct SetActiveChild { int32_t ChildIndex; float BlendTime; };

// v0.4.4: save/load automation (SFXGame_f_structs.h)
static_assert(sizeof(FSaveDescriptorRaw) == 0x28, "SFXSaveDescriptor layout");
static_assert(offsetof(FSaveDescriptorRaw, Index) == 0x20, "SFXSaveDescriptor layout");
static_assert(offsetof(FSaveDescriptorRaw, Type) == 0x24, "SFXSaveDescriptor layout");
struct CanSave { FStringRaw Reason; uint32_t ReturnValue; };            // BioPlayerController event
static_assert(offsetof(CanSave, ReturnValue) == 0x10, "CanSave layout");
struct NoParms { uint8_t unused[8]; };                                  // QuickSave (locals only)
// SFXEngine.QueueSaveGameCommand(Action, SaveDescriptor, Callback): what the Load menu calls
// (SFXSFHandler_Load.Callback_ConfirmLoadGame), with Action 1 = SaveGame_Load.
struct QueueSaveGameCommand { uint8_t Action; uint8_t pad[3]; FSaveDescriptorRaw SaveDescriptor; FScriptDelegateRaw Callback; };
static_assert(offsetof(QueueSaveGameCommand, SaveDescriptor) == 0x04, "QueueSaveGameCommand layout");
static_assert(offsetof(QueueSaveGameCommand, Callback) == 0x2C, "QueueSaveGameCommand layout");
struct ScriptDelegate { void* Object; FNameRaw FunctionName; };          // FScriptDelegate
// v0.18.21 (WORKLIST_2026-10-27 S4): SFXEngine.LoadSaveFromCallback(SFXSaveGameCommandEventArgs Args), the Load menu's
// callback (SetCurrentSaveGame + LoadSaveGame when Args.bSuccess); SFXGame_structs.h FSFXSaveGameCommandEventArgs (0x59)
struct LoadSaveFromCallback { FSaveDescriptorRaw Descriptor; TArrayRaw Careers; TArrayRaw CorruptedCareers; int32_t AdditionalFreeBytesNeeded;
                              int32_t TotalFreeBytes; int32_t PreparedSaveSize; uint32_t Flags; uint8_t Action; };
static_assert(offsetof(LoadSaveFromCallback, Careers) == 0x28 && offsetof(LoadSaveFromCallback, Flags) == 0x54 &&
              offsetof(LoadSaveFromCallback, Action) == 0x58, "SFXSaveGameCommandEventArgs layout");
constexpr uint32_t SaveCommandArgs_bSuccess = 0x00000001;
struct GetCurrentSaveDescriptor { FSaveDescriptorRaw ReturnValue; };   // v0.21.63: SFXEngine, native (SFXGame_f_structs.h)
static_assert(sizeof(ScriptDelegate) == 0x10, "FScriptDelegate layout");
// v0.21.64: BioPlayerController.SaveGame(int SaveIndex, optional delegate Callback) (SFXGame_f_structs.h)
struct SaveGameByIndex { int32_t SaveIndex; FScriptDelegateRaw Callback; uint8_t locals[0x2C]; };   // local SFXSaveDescriptor at 0x14
static_assert(offsetof(SaveGameByIndex, Callback) == 0x04 && offsetof(SaveGameByIndex, locals) == 0x14, "BioPlayerController.SaveGame layout");
// v0.21.65: BioPlayerController.SetCinematicMode (SFXGame_f_structs.h ABioPlayerController_execSetCinematicMode_Parms; locals to 0x4C)
struct SetCinematicMode { uint32_t bInCinematicMode, bHidePlayer, bAffectsHUD, bAffectsMovement, bAffectsTurning, bAffectsButtons;
                          void* SFXAction; uint8_t locals[0x30]; };
static_assert(offsetof(SetCinematicMode, SFXAction) == 0x18 && offsetof(SetCinematicMode, locals) == 0x20, "BioPlayerController.SetCinematicMode layout");

// v0.4.4: Kismet event mirroring (Engine_f_structs.h SequenceEvent.CheckActivate)
// v0.18.74 (O3): USeqEvent_TakeDamage_execHandleDamage_Parms
struct SeqTakeDamageHandle { void* inOriginator; void* inInstigator; void* inDamageType; float inAmount; FVectorRaw InHitLocation; void* DamageCauser; };
static_assert(offsetof(SeqTakeDamageHandle, inAmount) == 0x18 && offsetof(SeqTakeDamageHandle, InHitLocation) == 0x1C &&
              offsetof(SeqTakeDamageHandle, DamageCauser) == 0x28, "HandleDamage parms (LE3)");
struct RemoveConversation { void* pController; FStringRaw sReason; };   // v0.18.81: BioConversationManager.RemoveConversation (native)
static_assert(offsetof(RemoveConversation, sReason) == 0x08, "RemoveConversation parms (LE3)");
struct CheckActivate {
    void* inOriginator; void* inInstigator; uint32_t bTest; TArrayRaw ActivateIndices;
    uint32_t bPushTop; uint32_t bSFXForceThisFrame; uint32_t ReturnValue;
};
static_assert(offsetof(CheckActivate, bTest) == 0x10, "CheckActivate layout");
static_assert(offsetof(CheckActivate, ActivateIndices) == 0x14, "CheckActivate layout");
static_assert(offsetof(CheckActivate, bPushTop) == 0x24, "CheckActivate layout");
static_assert(offsetof(CheckActivate, bSFXForceThisFrame) == 0x28, "CheckActivate layout");
static_assert(offsetof(CheckActivate, ReturnValue) == 0x2C, "CheckActivate layout");

// Actor.TriggerEventClass (script): what BioPlayerController.TryUse calls on the used actor.
// Optional parameters get no defaults through ProcessEvent: pass ActivateIndex = -1 explicitly.
struct TriggerEventClass { void* InEventClass; void* inInstigator; int32_t ActivateIndex; uint32_t bTest;
                           TArrayRaw ActivatedEvents; uint32_t ReturnValue; };
static_assert(offsetof(TriggerEventClass, ActivateIndex) == 0x10, "TriggerEventClass layout");
static_assert(offsetof(TriggerEventClass, ActivatedEvents) == 0x18, "TriggerEventClass layout");
static_assert(offsetof(TriggerEventClass, ReturnValue) == 0x28, "TriggerEventClass layout");

// v0.4.4: companion weapon (Engine/SFXGame InventoryManager.SetCurrentWeapon)
struct SetCurrentWeapon { void* DesiredWeapon; };
// v0.21.236: BioEvtSysTrackProp's events (SDK LE3 SFXGame_f_structs.h); PropEquipWeapon and PropUnequipWeaponForInst begin alike
struct PropWeaponForInst { void* cWeapon; void* pStore; uint32_t bCurrentlyEquipped; };
struct PropUnequipWeapon { void* pActor; void* pWeaponIn; int32_t nSpawned; };
struct SetWeaponImmediately { void* WpnForSwitch; uint32_t ReturnValue; };   // v0.21.235: SFXInventoryManager (SFXGame.txt #36034)
// v0.18.110 (D1): Engine_f_structs.h AInventoryManager_execCreateInventory_Parms (ReturnValue at 0x0C, unaligned)
struct CreateInventory { void* NewInventoryItemClass; uint32_t bDoNotActivate; uint8_t ReturnValue[8]; uint8_t pad[4]; };
static_assert(offsetof(CreateInventory, ReturnValue) == 0x0C, "InventoryManager.CreateInventory layout");
// v0.18.8b (22c C1): SFXPawn.PlayHit(Damage, instigatedBy, HitLocation, DamageType, Momentum, HitInfo, DamageCauser)
struct PlayHit { float Damage; void* instigatedBy; FVectorRaw HitLocation; void* DamageType; FVectorRaw Momentum; uint8_t HitInfo[0x28]; void* DamageCauser; };
static_assert(offsetof(PlayHit, HitInfo) == 0x2C && offsetof(PlayHit, DamageCauser) == 0x54, "SFXPawn.PlayHit parms");
// v0.18.8 (R1): RvrClientEffectManager (SFXGame_f_structs.h) and MaterialInstance.SetScalarParameterValue (Engine)
struct GetClientEffectManager { void* ReturnValue; };
struct ClientEffectStart { void* pEffect; void* pInstigator; FVectorRaw vParams; uint32_t ReturnValue[4]; };
struct ClientEffectStop { void* pEffect; uint32_t Id[4]; uint32_t bAllowCooldown; void* pOwner; };
struct SetScalarParameterValue { FNameRaw ParameterName; float Value; };
static_assert(offsetof(ClientEffectStart, ReturnValue) == 0x1C, "RvrClientEffectManager.Start parms");
static_assert(offsetof(ClientEffectStop, bAllowCooldown) == 0x18 && offsetof(ClientEffectStop, pOwner) == 0x1C, "RvrClientEffectManager.Stop parms");
static_assert(offsetof(SetScalarParameterValue, Value) == 0x08, "SetScalarParameterValue parms");
// v0.21.11 (A3): ParticleSystemComponent.SetVectorParameter (Engine_f_structs.h 19961: FName 0x00, FVector 0x08)
struct SetVectorParameter { FNameRaw ParameterName; FVectorRaw Param; };
static_assert(offsetof(SetVectorParameter, Param) == 0x08 && sizeof(SetVectorParameter) == 0x14, "ParticleSystemComponent.SetVectorParameter parms");
// v0.21.24 (automation item 3, RecipeSteps goto): Controller.FindPathToward / FindPathTo (Engine_f_structs.h 10167 / 10178)
struct ControllerFindPathToward { void* anActor; uint32_t bWeightDetours; int32_t MaxPathLength; uint32_t bReturnPartial; void* ReturnValue; };
static_assert(offsetof(ControllerFindPathToward, ReturnValue) == 0x14 && sizeof(ControllerFindPathToward) == 0x1C, "Controller.FindPathToward parms");
struct ControllerFindPathTo { FVectorRaw aPoint; int32_t MaxPathLength; uint32_t bReturnPartial; void* ReturnValue; };
static_assert(offsetof(ControllerFindPathTo, ReturnValue) == 0x14 && sizeof(ControllerFindPathTo) == 0x1C, "Controller.FindPathTo parms");
// v0.21.24 (RecipeSteps shoot): PlayerController.StartFire / StopFire (Engine_classes.h 8535: optional byte FireModeNum)
struct PCFire { uint8_t FireModeNum; };
static_assert(sizeof(PCFire) == 1, "PlayerController.StartFire/StopFire parms");
// v0.21.25 (RecipeSteps wheel): SFXSFHandler_PowerWheel.HoverPowerIcon (SFXGame_f_structs.h 25533: an event; its locals oIcon
// 0x08 and nmPower 0x10 follow, the spare bytes cover them)
struct PowerWheelHover { int32_t nIconIndex; uint32_t bSkipTransition; uint8_t locals[0x20]; };
static_assert(offsetof(PowerWheelHover, bSkipTransition) == 0x04, "SFXSFHandler_PowerWheel.HoverPowerIcon parms");
// v0.21.38 (RecipeSteps cover): SFXGameModeDefault.TryAcquireCover / TryExitCover (SFXGame_f_structs.h 62908 / 62894; script in
// E:\ME LE 3 DUMP\SFXGame.txt #28429 / #28433: the action key's TapAction/HoldAction reach them); the spare bytes cover their locals
struct GameModeTryAcquireCover { uint32_t bWideCheck; uint32_t bTestOnly; uint32_t ReturnValue; uint8_t locals[0x60]; };
static_assert(offsetof(GameModeTryAcquireCover, ReturnValue) == 0x08, "SFXGameModeDefault.TryAcquireCover parms");
struct GameModeTryExitCover { uint32_t ReturnValue; uint8_t locals[0x10]; };
struct InterpSetPosition { float NewPosition; uint32_t bJump; };   // v0.21.225: SeqAct_Interp.SetPosition (SDK LE3 Engine_functions.cpp 75665)
static_assert(sizeof(InterpSetPosition) == 8, "SeqAct_Interp.SetPosition parms");
// v0.21.223 (RecipeSteps newgame / charcreate): BioWorldInfo.RequestStartNewGame (SFXGame_f_structs.h 14733; script SFXGame.txt #18035) and
// BioSFHandler_NewCharacter.HandleEvent (23274; #20259, the PC class's #20913); the spare bytes cover their locals
struct RequestStartNewGame { uint32_t bFemale; FNameRaw RemoteEvent; uint32_t bLegacySave; uint32_t bImportSave; uint8_t locals[0x40]; };
static_assert(offsetof(RequestStartNewGame, bLegacySave) == 0x0C, "BioWorldInfo.RequestStartNewGame parms");
struct NewCharacterHandleEvent { uint8_t nCommand; uint8_t pad[3]; TArrayRaw lstArguments; uint8_t locals[0x60]; };
static_assert(offsetof(NewCharacterHandleEvent, lstArguments) == 0x04, "BioSFHandler_NewCharacter.HandleEvent parms");
static_assert(sizeof(FStringRaw) == 0x10, "FString");
// BioPawn.IsInCover (native final, SFXGame_f_structs.h 43263)
struct BioPawnIsInCover { uint32_t ReturnValue; };
// CoverLink.GetSlotLocation (native, Engine_f_structs.h 7774)
struct CoverLinkGetSlotLocation { int32_t SlotIdx; uint32_t bForceUseOffset; FVectorRaw ReturnValue; };
static_assert(offsetof(CoverLinkGetSlotLocation, ReturnValue) == 0x08 && sizeof(CoverLinkGetSlotLocation) == 0x14, "CoverLink.GetSlotLocation parms");
} // namespace Parms

// v0.6.0 medi-gel (EInventoryResourceTypes: 0 credits, 1 medi-gel, 3 grenades).
constexpr uint8_t InvResource_MediGel = 1;
// SFXPower_Unity.pcc (SFXPowerCustomAction_Unity defaults): with plot bool SuperMedigelPlotInt set, a
// cast keeps its medi-gel when FRand() <= SuperMedigelChance.
constexpr int32_t Plot_SuperMedigel = 19510;
// v0.8.0 item 31: SFXGame_classes.h ESFXVocalizationEventID values used for player squadmates.
constexpr uint8_t kVocKilledTargetHenchman = 15;
constexpr uint8_t kVocUsingPower = 19;
constexpr uint8_t kVocChangingWeapon = 20;
constexpr float SuperMedigelChance = 0.5f;

#pragma pack(pop)

} // namespace Sdk
} // namespace ME3Coop
