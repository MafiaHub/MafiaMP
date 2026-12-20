#pragma once

#include "sdk/entities/c_human_2.h"
#include "sdk/ue/game/humanai/c_character_controller.h"
#include "sdk/ue/game/humanai/c_character_state_handler.h"
#include "sdk/ue/game/humanai/c_character_state_handler_base_locomotion.h"
#include "sdk/ue/game/humanai/c_character_state_handler_move.h"

extern thread_local bool CreateNetCharacterController;

namespace MafiaMP::Game::Overrides {
    class CharacterController : public SDK::ue::game::humanai::C_CharacterController {
      private:
        static uintptr_t _vfTables[2];

        SDK::ue::game::humanai::C_CharacterStateHandler::E_State_Handler_Type _desiredHandlerType = SDK::ue::game::humanai::C_CharacterStateHandler::E_SHT_NONE;
        SDK::E_HumanMoveMode _humanMoveMode                                                         = SDK::E_HumanMoveMode::E_HMM_NONE;
        bool _stalkMoveOverride                                                                   = false;
        bool _skipStartTransition                                                                 = false;
        bool _youthful                                                                            = false;
        bool _isSprintingOverride                                                                 = false;
        float _sprintMoveSpeed                                                            = 0.0f;
        float _animMoveSpeed                                                              = 0.0f;
        // While set, the game's own locomotion update drives this controller and AI requests reach
        // it, for instance to run a scripted animation.
        bool _gameDriven = false;

        CharacterController();

      public:
        typedef void *(__fastcall *OrigConstructor_t)(SDK::ue::game::humanai::C_CharacterController *, SDK::C_Human2 *);

        virtual ~CharacterController();
        void operator delete(void *);

        static CharacterController *Create(OrigConstructor_t, SDK::C_Human2 *);
        static bool IsInstanceOfClass(void *);

        uint64_t GetState(uintptr_t) override;
        uint64_t GetMoveMode() override;

        void OnEvent(SDK::C_Entity *, int) override;

        void ActivateVehicleStateHandler(SDK::ue::game::humanai::C_CharacterStateHandler *, bool unk);
        void SwitchHandler(SDK::ue::game::humanai::C_CharacterStateHandler::E_State_Handler_Type desiredHandlerType);
        void OnUpdateLocomotionHandlers(float dt);

        void SetDesiredHandlerType(SDK::ue::game::humanai::C_CharacterStateHandler::E_State_Handler_Type desiredHandlerType) {
            _desiredHandlerType = desiredHandlerType;
        }

        void SetStalkMoveOverride(bool shouldStalk) {
            _stalkMoveOverride = shouldStalk;
        }
        // A replicated ped has no input to pace the idle-to-move transition with: go straight to the move cycle.
        void SetSkipStartTransition(bool skip) {
            _skipStartTransition = skip;
        }

        // Keep the look's pedestrian age and weight at zero while moving, as the game does for its own player.
        void SetYouthful(bool youthful) {
            _youthful = youthful;
        }

        void SetMoveStateOverride(SDK::E_HumanMoveMode hmm, bool isSprinting, float sprintMoveSpeed) {
            _humanMoveMode            = hmm;
            _isSprintingOverride     = isSprinting;
            _sprintMoveSpeed          = sprintMoveSpeed;
        }
        void SetAnimMoveSpeed(float animMoveSpeed) {
            _animMoveSpeed = animMoveSpeed;
        }

        void SetGameDriven(bool gameDriven) {
            _gameDriven = gameDriven;
        }
        bool IsGameDriven() const {
            return _gameDriven;
        }
    };
}
