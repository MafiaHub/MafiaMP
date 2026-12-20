#pragma once

#include <chrono>
#include <vector>

#include "shared/entities/human_entity.h"

#include "sdk/entities/c_player_2.h"
#include "sdk/game/ai/s_human_ai_request_play_anim_named.h"

#include "game/overrides/character_controller.h"
#include "game/streaming/entity_tracking_info.h"

#include <mafianet/replica_manager3.h>

#include <utils/interpolator.h>

#include <cstdint>

enum CarEnterStates {
    STATE_OUTSIDE,
    STATE_ENTERING,
    STATE_LEAVING,
    STATE_INSIDE
};

namespace MafiaMP::Core::Modules {
    // Client-side replicated human: a HumanEntity that also owns and drives the local game ped.
    // Remote humans apply the replicated state to their ped (interpolated); the local player reads
    // its ped back into the replicated state each frame so it serializes upstream.
    class Human final : public Shared::Entities::HumanEntity {
      public:
        SDK::C_Human2 *human                                 = nullptr;
        Game::Overrides::CharacterController *charController = nullptr;
        Game::Streaming::EntityTrackingInfo *info            = nullptr;
        Framework::Utils::Interpolator interpolator {};

        // Local enter/leave-vehicle state machine.
        CarEnterStates enterState = STATE_OUTSIDE;
        bool enterForced          = false;
        bool leaveForced          = false;
        // When the last enter, leave or seat-switch action was issued. A ped still not seated
        // kCarActionTimeout after an enter is warped into its seat; one still in its car that long
        // after a leave has the leave retried, forced.
        std::chrono::steady_clock::time_point carActionIssuedAt {};
        static constexpr auto kCarActionTimeout = std::chrono::seconds(2);

        // A scripted animation: the request handed to the character controller, which keeps only weak
        // pointers to it, held until the animation ends. While it is held, a remote ped is not forced
        // into its replicated state, which would cancel the animation.
        SDK::game::ai::S_HumanAIRequestPlayAnimNamed *animationRequest = nullptr;
        // When the request was handed over, and whether its animation has played since. One that has
        // not started within the timeout never will (unknown name, or the ped could not play it); a
        // remote ped waits longer, as it learns that its owner started from replication.
        std::chrono::steady_clock::time_point animationRequestedAt {};
        bool animationStarted                              = false;
        static constexpr auto kLocalAnimationStartTimeout  = std::chrono::milliseconds(1000);
        static constexpr auto kRemoteAnimationStartTimeout = std::chrono::milliseconds(1500);

        // Play an animation by name, looping it until stopped when asked to.
        void PlayAnimation(char const *animationName, bool loop);
        void StopAnimation();
        // Drop the request without reapplying the replicated state, for a ped about to go away.
        void ReleaseAnimation();

        bool isLocalPlayer = false;

        // Animation descriptors of the owner's ped (they pick its gait and weapon grip), applied to this remote ped every frame.
        std::vector<uint64_t> descriptors;

        // Remote humans: the spawn profile `info` was requested for, or the last one that failed to
        // spawn, so a failure is not retried every frame.
        uint64_t appliedSkin = 0;
        // Remote humans: a ped cannot change spawn profile in place, so one of the new profile is
        // requested beside the current one and replaces it once spawned.
        Game::Streaming::EntityTrackingInfo *reskinInfo = nullptr;
        uint64_t reskinSkin                             = 0;

        // --- Replica3 hooks ---
        void OnConstructed() override;
        void DeallocReplica(MafiaNet::Connection_RM3 *sourceConnection) override;
        void SerializeFields(Framework::Networking::Replication::FieldSerializer &fields) override;
        // Server overrode our state (teleport): move the game ped to the forced transform.
        void OnStateForced() override;

        // Per-frame driver for this human.
        void Frame();

        // Local player: switch the game's player model to modelHash when it changed.
        void ApplyLocalSkin();

        // Remote humans: request a ped of modelHash when it changed. Not called from Frame(), which
        // also runs from the entity factory's own request callback.
        void UpdateRemoteSkin();

        // Teleport the local player's game ped to this entity's replicated transform.
        void TeleportLocalToReplicated();

        // --- Module setup (called once from the client world) ---
        static void Install();
        static void UpdateAll();
        static Human *GetByPed(SDK::C_Human2 *ptr);

        // The melee handler picked an attack move (hooked); the local player's is relayed to the others.
        static void OnMeleeAttack(void *handler);
        // Plays an attack's animation state on this ped, as the owner's game picked it.
        void PlayMelee(uint64_t state);

      private:
        void BindLocalPlayer();
        Game::Streaming::EntityTrackingInfo *RequestPed();
        void ApplyRemote();
        void ApplyRemoteTransform();
        bool ApplyRemoteCarExit();
        bool FollowAnimation();
        void ApplyRemoteSeatSwitch();
        void ReadLocal();
        void ReadLocalCarSeat();
        void SendDescriptors();
        void EnforceDescriptors();
        void DrawNametag();
    };
} // namespace MafiaMP::Core::Modules
