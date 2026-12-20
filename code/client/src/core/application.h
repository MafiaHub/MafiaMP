#pragma once

#include <memory>

#include <utils/safe_win32.h>

#include "../game/helpers/districts.h"
#include "../game/streaming/entity_factory.h"

#include "luavm.h"
#include "ui/chat.h"
#include "ui/console.h"

#include "dev_features.h"

#include "local_player_events.h"

#include "game/helpers/game_input.h"

#include <integrations/client/instance.h>
#include <utils/command_processor.h>
#include <utils/states/machine.h>

namespace MafiaMP::Shared::Entities {
    class HumanEntity;
} // namespace MafiaMP::Shared::Entities

namespace MafiaMP::Core {
    class Application: public Framework::Integrations::Client::Instance {
      private:
        std::shared_ptr<Framework::Utils::States::Machine> _stateMachine;
        std::shared_ptr<UI::Console> _console;
        std::shared_ptr<UI::Chat> _chat;
        std::shared_ptr<Game::Streaming::EntityFactory> _entityFactory;
        std::shared_ptr<Framework::Utils::CommandProcessor> _commandProcessor;
        std::shared_ptr<MafiaMP::Game::GameInput> _input;
        std::shared_ptr<LuaVM> _luaVM;
        Shared::Entities::HumanEntity *_localPlayer = nullptr;
        LocalPlayerEvents _localPlayerEvents;
        DevFeatures _devFeatures;

        float _tickInterval = 0.01667f;

        int _lockControlsCounter   = 0;
        bool _lockControlsBypassed = false;

        int _mainMenuViewId = -1;

        // Connect progress for the connect screen, and the server content step that follows the download.
        Framework::Integrations::Client::ConnectionPhase _connectionPhase = Framework::Integrations::Client::ConnectionPhase::Disconnected;
        Framework::Integrations::Client::AssetDownloadStatus _assetStatus {};
        uint64_t _contentGeneration = 0;
        bool _contentPending        = false;
        std::string _connectError;
        std::string _notice;        // why the last session ended, shown on the main menu
        double _noticeSince = -1.0; // ImGui time the notice first appeared

      private:
        Game::Helpers::Districts _lastDistrictID = Game::Helpers::Districts::UNSPECIFIED;

        void ProcessLockControls(bool lock);

      public:
        void PostInit() override;
        void PreShutdown() override;
        void PostUpdate() override;
        void PostRender() override;

        void ModuleRegister(Framework::Scripting::Engine *engine) override;

        void OnConnectionFinalized(float serverTickRate) override;
        void OnConnectionClosed() override;
        void OnConnectionPhaseChanged(Framework::Integrations::Client::ConnectionPhase phase) override;
        void OnAssetsDownloadProgress(const Framework::Integrations::Client::AssetDownloadStatus &status) override;
        Framework::Integrations::Client::InitialAssetProcessingDecision OnInitialAssetDownloadReady(uint64_t generation, const Framework::Integrations::Client::AssetDownloadStatus &status) override;
        void OnResourceAssetPaksChanged() override;

        // Full-screen card shown while joining: phase, download and unpack progress.
        void DrawConnectCard();
        // Tells the player on the main menu why the last session ended (kick reason, failed content).
        void DrawNotice();
        void PollGameContent();
        void OnChatMessageReceived(const Framework::Networking::RPC::ChatMessage &msg) override;

        void InitNetworkingMessages();
        void InitRPCs();

        void PimpMyImGUI();
        void UpdateCursorStyle();

        void LockControls(bool lock);
        bool AreControlsLocked() const {
            return _lockControlsCounter > 0;
        }
        void ToggleLockControlsBypass();
        bool AreControlsLockedBypassed() const {
            return _lockControlsBypassed;
        }

        std::shared_ptr<Framework::Utils::States::Machine> GetStateMachine() const {
            return _stateMachine;
        }

        std::shared_ptr<Game::Streaming::EntityFactory> GetEntityFactory() const {
            return _entityFactory;
        }

        float GetTickInterval() const {
            return _tickInterval;
        }

        // Interpolator delays are in milliseconds; the tick interval is in seconds.
        float GetTickIntervalMs() const {
            return _tickInterval * 1000.0f;
        }

        std::shared_ptr<Framework::Utils::CommandProcessor> GetCommandProcessor() const {
            return _commandProcessor;
        }

        Framework::Input::IInput *GetBaseInput() const override {
            return _input.get();
        }

        std::shared_ptr<MafiaMP::Game::GameInput> GetInput() const {
            return _input;
        }

        std::shared_ptr<UI::Console> GetConsole() const {
            return _console;
        }

        std::shared_ptr<UI::Chat> GetChat() const {
            return _chat;
        }

        std::shared_ptr<LuaVM> GetLuaVM() const {
            return _luaVM;
        }

        Shared::Entities::HumanEntity *GetLocalPlayer() const {
            return _localPlayer;
        }

        void SetLocalPlayer(Shared::Entities::HumanEntity *player) {
            _localPlayer = player;
        }

        LocalPlayerEvents &GetLocalPlayerEvents() {
            return _localPlayerEvents;
        }

        uint64_t GetLocalPlayerID();
        MafiaNet::PeerGuid GetLocalPlayerOwnerID();

        Game::Helpers::Districts GetLastDistrictID() const {
            return _lastDistrictID;
        }

        void SetLastDistrictID(Game::Helpers::Districts id) {
            _lastDistrictID = id;
        }

        int GetMainMenuViewId() const {
            return _mainMenuViewId;
        }
    };

    extern std::unique_ptr<Application> gApplication;
    extern std::string gProjectPath;
} // namespace MafiaMP::Core
