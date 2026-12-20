#include "main_menu.h"
#include "states.h"

#include <utils/safe_win32.h>
#include <utils/states/machine.h>

#include <cstring>
#include <nlohmann/json.hpp>
#include <string>

#include "../../game/helpers/controls.h"

#include "../application.h"
#include "../game_content.h"

namespace MafiaMP::Core::States {
    MainMenuState::MainMenuState() {}

    MainMenuState::~MainMenuState() {}

    int32_t MainMenuState::GetId() const {
        return StateIds::MainMenu;
    }

    const char *MainMenuState::GetName() const {
        return "MainMenu";
    }

    bool MainMenuState::OnEnter(Framework::Utils::States::Machine *) {
        // Reset the states
        _shouldProceedOfflineDebug = false;
        _shouldProceedConnection   = false;

        // Lock controls
        gApplication->LockControls(true);

        // Grab the view from the application
        auto const view = gApplication->GetWebManager()->GetView(gApplication->GetMainMenuViewId());
        if (!view) {
            return false;
        }

        view->Display(true);
        view->Focus(true);

        // Bind the event listeners
        view->AddEventListener("RUN_SANDBOX", [this](std::string eventPayload) {
            _shouldProceedOfflineDebug = true;
        });

        view->AddEventListener("EXIT_APP", [this](std::string eventPayload) {
            TerminateProcess(GetCurrentProcess(), 0);
        });

        view->AddEventListener("CONNECT_TO_HOST", [this](std::string eventPayload) {
            auto const parsedPayload = nlohmann::json::parse(eventPayload);

            // Make sure the payload is valid
            if (!parsedPayload.count("host") || !parsedPayload.count("port")) {
                Framework::Logging::GetLogger("StateMachine")->critical("Invalid payload for CONNECT_TO_HOST event");
                return;
            }

            // Make sure the port is valid
            if (!parsedPayload["port"].is_number()) {
                Framework::Logging::GetLogger("StateMachine")->critical("Invalid port for CONNECT_TO_HOST event");
                return;
            }

            // Make sure the host is valid
            if (!parsedPayload["host"].is_string() || parsedPayload["host"].get<std::string>().empty()) {
                Framework::Logging::GetLogger("StateMachine")->critical("Invalid host for CONNECT_TO_HOST event");
                return;
            }

            // Update the application state for further usage
            Framework::Integrations::Client::CurrentState newApplicationState = gApplication->GetCurrentState();
            newApplicationState.host                                          = parsedPayload["host"];
            newApplicationState.port                                          = parsedPayload["port"];
            newApplicationState.nickname                                      = "Player";
            if (gApplication->GetPresence()->IsInitialized()) {
                discord::User currUser {};
                gApplication->GetPresence()->GetUserManager().GetCurrentUser(&currUser);
                const char* username = currUser.GetUsername();
                if (username && strlen(username) > 0) {
                    newApplicationState.nickname = username;
                }
            }
            gApplication->SetCurrentState(newApplicationState);

            // Request transition to next state (session connection)
            _shouldProceedConnection = true;
        });

        // A server to join without asking: this launch is a restart that mounted its content, or the
        // launcher was started with --connect.
        if (const auto pending = GameContent::Get().TakePendingConnect()) {
            Framework::Integrations::Client::CurrentState state = gApplication->GetCurrentState();
            state.host                                          = pending->host;
            state.port                                          = pending->port;
            state.nickname                                      = "Player";
            if (gApplication->GetPresence()->IsInitialized()) {
                discord::User currUser {};
                gApplication->GetPresence()->GetUserManager().GetCurrentUser(&currUser);
                const char *username = currUser.GetUsername();
                if (username && strlen(username) > 0) {
                    state.nickname = username;
                }
            }
            gApplication->SetCurrentState(state);
            Framework::Logging::GetLogger("StateMachine")->info("Joining {}:{} as asked at launch", state.host, state.port);
            _shouldProceedConnection = true;
        }
        return true;
    }

    bool MainMenuState::OnExit(Framework::Utils::States::Machine *) {
        // Grab the view from the application
        auto const view = gApplication->GetWebManager()->GetView(gApplication->GetMainMenuViewId());
        if (!view) {
            return false;
        }

        // Unbind the event listeners
        view->RemoveEventListener("RUN_SANDBOX");
        view->RemoveEventListener("CONNECT_TO_HOST");
        view->RemoveEventListener("EXIT_APP");

        // Hide the view
        view->Display(false);
        view->Focus(false);

        // Unlock controls
        gApplication->LockControls(false);
        return true;
    }

    bool MainMenuState::OnUpdate(Framework::Utils::States::Machine *machine) {
        gApplication->GetImGUI()->PushWidget([&]() {
            gApplication->DrawNotice();
        });

        auto const view = gApplication->GetWebManager()->GetView(gApplication->GetMainMenuViewId());
        if (!view) {
            return false;
        }

        if (_shouldProceedOfflineDebug) {
            machine->RequestNextState(StateIds::SessionOfflineDebug);
        }
        if (_shouldProceedConnection) {
            machine->RequestNextState(StateIds::SessionConnection);
        }
        return _shouldProceedConnection || _shouldProceedOfflineDebug;
    }
} // namespace MafiaMP::Core::States
