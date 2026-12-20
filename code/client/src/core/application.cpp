#include "application.h"

#include <cppfs/fs.h>
#include "shared/version.h"
#include <utils/version.h>
#include <logging/logger.h>

#include "states/game_setup.h"
#include "states/initialize.h"
#include "states/main_menu.h"
#include "states/session_connected.h"
#include "states/session_connection.h"
#include "states/session_disconnection.h"
#include "states/session_offline_debug.h"
#include "states/shutdown.h"
#include "states/states.h"

#include "game/helpers/controls.h"
#include "game/streaming/entity_factory.h"
#include "sdk/ue/game/vehicle/c_vehicle.h"
#include "sdk/ue/gfx/environmenteffects/c_gfx_environment_effects.h"

#include "external/imgui/widgets/corner_text.h"

#include "shared/entities/human_entity.h"
#include "shared/rpc/ids.h"

#include "builtins/builtins.h"
#include "modules/human.h"
#include "modules/vehicle.h"

#include "application_module.h"
#include "game_content.h"
#include "shared/content/game_content_policy.h"

#include <networking/network_peer.h>
#include <mafianet/bit_stream.h>
#include <mafianet/string.h>

#include <optional>

#include <d3d11.h>
#include <WICTextureLoader.h>

namespace MafiaMP::Core {
    std::unique_ptr<Application> gApplication;

    namespace {
        // Wire: <optional weatherSet><optional dayTimeHours>
        void OnSetEnvironment(MafiaNet::BitStream *bs, MafiaNet::Packet *, void *) {
            std::optional<MafiaNet::RakString> weatherSet;
            std::optional<float> dayTimeHours;

            bool hasWeather = false;
            bs->Read(hasWeather);
            if (hasWeather) {
                MafiaNet::RakString value;
                bs->Read(value);
                weatherSet = value;
            }

            bool hasDayTime = false;
            bs->Read(hasDayTime);
            if (hasDayTime) {
                float value = 0.0f;
                bs->Read(value);
                dayTimeHours = value;
            }

            const auto gfx = SDK::ue::gfx::environmenteffects::C_GfxEnvironmentEffects::GetInstance();
            if (!gfx) {
                return;
            }
            if (weatherSet.has_value()) {
                gfx->GetWeatherManager()->SetWeatherSet(weatherSet->C_String(), 1.0f);
            }
            if (dayTimeHours.has_value()) {
                gfx->GetWeatherManager()->SetDayTimeHours(*dayTimeHours);
            }
        }
    } // namespace

    void Application::PostInit() {
        // Create the state machine and initialize
        _stateMachine = std::make_shared<Framework::Utils::States::Machine>();
        _stateMachine->RegisterState<States::GameSetupState>();
        _stateMachine->RegisterState<States::InitializeState>();
        _stateMachine->RegisterState<States::MainMenuState>();
        _stateMachine->RegisterState<States::SessionConnectionState>();
        _stateMachine->RegisterState<States::SessionConnectedState>();
        _stateMachine->RegisterState<States::SessionDisconnectionState>();
        _stateMachine->RegisterState<States::SessionOfflineDebugState>();
        _stateMachine->RegisterState<States::ShutdownState>();

        // Create the entity factory
        _entityFactory = std::make_shared<Game::Streaming::EntityFactory>();

        // Register other things
        InitNetworkingMessages();

        _commandProcessor = std::make_shared<Framework::Utils::CommandProcessor>();
        _input            = std::make_shared<MafiaMP::Game::GameInput>();
        _console          = std::make_shared<UI::Console>(_commandProcessor);
        _chat             = std::make_shared<UI::Chat>();

        if (GetWebManager()) {
            Framework::GUI::ViewportConfiguration vhConfiguration;
            RECT vhRect;
            GetClientRect(gApplicationModuleContext.windowHandle, &vhRect);
            vhConfiguration = {
                vhRect.right - vhRect.left,
                vhRect.bottom - vhRect.top,
            };
            if (const auto result = GetWebManager()->Init(gProjectPath, vhConfiguration, GetRenderer(), false); !result) {
                Framework::Logging::GetLogger("Web")->error("Failed to initialize web manager: {}", result.GetError().message);
                return;
            }
        }

        _chat->SetOnMessageSentCallback([this](const std::string &msg) {
            SendChatMessage(msg);
        });

        // setup debug routines
        _devFeatures.Init();

        // Entity types and their RPC handlers are registered in InitNetworkingMessages (Install).

        // Setup Lua VM wrapper
        _luaVM = std::make_shared<LuaVM>();

        // Setup the main menu UI
        const auto vhConfiguration = GetWebManager()->GetViewportConfiguration();
        _mainMenuViewId            = GetWebManager()->CreateView("https://mafiamp.web.app", vhConfiguration.width, vhConfiguration.height);

        // This must always be the last call
        _stateMachine->RequestNextState(States::StateIds::Initialize);
    }

    void Application::PreShutdown() {
        if (_entityFactory) {
            _entityFactory->ReturnAll();
        }

        _devFeatures.Shutdown();
    }

    void Application::PostUpdate() {
        if (_stateMachine) {
            _stateMachine->Update();
        }

        PollGameContent();

        if (_entityFactory) {
            _entityFactory->Update();
        }

        // Drive replicated entities into the game each frame.
        Core::Modules::Human::UpdateAll();
        Core::Modules::Vehicle::UpdateAll();

        static bool isStyleInitialized = false;
        if (!isStyleInitialized) {
            PimpMyImGUI();
            isStyleInitialized = true;
        }

        // Check if any view is focused and lock/unlock controls
        // TODO: First synchronize open states of all our windows before we enable this feature.
        /*if (GetWebManager() && !_console->IsOpen()) {
            Framework::GUI::View *mainMenuView = GetWebManager()->GetView(_mainMenuViewId);

            if (!mainMenuView->HasFocus()) {
                LockControls(GetWebManager()->IsAnyGCViewFocused());
            }
        }*/

        // Tick discord instance - Temporary
        const auto discordApi = Core::gApplication->GetPresence();
        if (discordApi && discordApi->IsInitialized()) {
            discordApi->SetPresence("Freeroam", "Screwing around", discord::ActivityType::Playing);
        }

        // Console UI
        Core::gApplication->GetImGUI()->PushWidget([&]() {
            _console->Update();

            if (_input->IsKeyPressed(FW_KEY_F8)) {
                _console->Toggle();
            }
        });

        Core::gApplication->GetImGUI()->PushWidget([&]() {
            UpdateCursorStyle();

            // Do not show MP details and debug info in main menu
            if (gApplication->GetStateMachine()->GetCurrentState()->GetId() == States::MainMenu) {
                return;
            }

            _devFeatures.Update();

            using namespace Framework::External::ImGUI::Widgets; // For DrawCornerText() and Corner enum
            const auto net = GetNetworkingEngine()->GetNetworkClient();

            // Bypass locked controls
            if (AreControlsLocked() && net->GetConnectionState() != Framework::Networking::PeerState::CONNECTING) {
                DrawCornerText(CORNER_RIGHT_TOP, fmt::format("Press F1 to {} controls locked", AreControlsLockedBypassed() ? "RESTORE" : "BYPASS "));

                if (_input->IsKeyPressed(FW_KEY_F1)) {
                    ToggleLockControlsBypass();
                }
            }

            // versioning
            DrawCornerText(CORNER_RIGHT_BOTTOM, "Mafia: Multiplayer");
            DrawCornerText(CORNER_RIGHT_BOTTOM, fmt::format("Framework version: {} ({})", Framework::Utils::Version::rel, Framework::Utils::Version::git));
            DrawCornerText(CORNER_RIGHT_BOTTOM, fmt::format("MafiaMP version: {} ({})", MafiaMP::Version::rel, MafiaMP::Version::git));

            // connection details
            const auto networkClient     = Core::gApplication->GetNetworkingEngine()->GetNetworkClient();
            const auto connState         = networkClient->GetConnectionState();
            const auto ping              = networkClient->GetPing();
            const char *connStateNames[] = {"Connecting", "Online", "Offline"};

            DrawCornerText(CORNER_LEFT_BOTTOM, fmt::format("Connection: {}", connStateNames[static_cast<int>(connState)]));
            DrawCornerText(CORNER_LEFT_BOTTOM, fmt::format("Ping: {}", ping));
        });

        if (_input) {
            _input->Update();
        }
    }

    void Application::PostRender() {}

    void Application::ModuleRegister(Framework::Scripting::Engine *engine) {
        if (!engine || !engine->IsInitialized()) {
            return;
        }

        v8::Isolate *isolate = engine->GetIsolate();
        v8::Locker locker(isolate);
        v8::Isolate::Scope isolateScope(isolate);
        v8::HandleScope handleScope(isolate);
        v8::Local<v8::Context> context = engine->GetContext();
        v8::Context::Scope contextScope(context);

        MafiaMP::Scripting::Builtins::Register(isolate, context);
    }

    // The local player's avatar arrives via replication and binds itself (ClientHuman binds to the
    // game's local player and calls SetLocalPlayer); the handshake only carries the tick rate.
    void Application::OnConnectionFinalized(float serverTickRate) {
        _tickInterval = serverTickRate;
        _stateMachine->RequestNextState(States::StateIds::SessionConnected);
        Framework::Logging::GetLogger(FRAMEWORK_INNER_NETWORKING)->info("Connection established!");
    }

    void Application::OnConnectionPhaseChanged(Framework::Integrations::Client::ConnectionPhase phase) {
        _connectionPhase = phase;
        if (phase == Framework::Integrations::Client::ConnectionPhase::Connecting) {
            _assetStatus = {};
            _notice.clear();
        }
    }

    void Application::OnAssetsDownloadProgress(const Framework::Integrations::Client::AssetDownloadStatus &status) {
        _assetStatus = status;
    }

    // Every pak is on disk. Game files among them are unpacked and mounted before any resource
    // starts; a server without any still passes here, so content left mounted by another server
    // is taken off.
    Framework::Integrations::Client::InitialAssetProcessingDecision Application::OnInitialAssetDownloadReady(uint64_t generation, const Framework::Integrations::Client::AssetDownloadStatus &status) {
        _assetStatus = status;
        std::vector<GameContent::Pak> paks;
        for (const auto &pak : GetResourceAssetPaks()) {
            if (Shared::Content::GameContentPolicy::IsGameLane(pak.info.lane)) {
                paks.push_back({pak.resource, pak.info.lane, pak.info.sha256, pak.path});
            }
        }
        if (paks.empty() && GameContent::Get().GetMountedCount() == 0) {
            return Framework::Integrations::Client::InitialAssetProcessingDecision::Continue;
        }
        const auto state   = GetCurrentState();
        _contentGeneration = generation;
        _contentPending    = true;
        GameContent::Get().Begin(std::move(paks), state.host, state.port);
        return Framework::Integrations::Client::InitialAssetProcessingDecision::Defer;
    }

    void Application::PollGameContent() {
        if (!_contentPending) {
            return;
        }
        switch (GameContent::Get().Poll()) {
        case GameContent::State::Ready:
            _contentPending = false;
            CompleteDeferredInitialAssetProcessing(_contentGeneration, true);
            break;
        case GameContent::State::Failed:
            _contentPending = false;
            _connectError   = GameContent::Get().GetError();
            CompleteDeferredInitialAssetProcessing(_contentGeneration, false);
            break;
        case GameContent::State::RestartRequired:
            _contentPending = false;
            GameContent::Get().Restart();
        default: break;
        }
    }

    // A resource changed its paks while the session runs (hot reload). The game has read the old
    // files already; they are picked up on the next connect, which restarts if it has to.
    void Application::OnResourceAssetPaksChanged() {
        if (_connectionPhase == Framework::Integrations::Client::ConnectionPhase::InGame) {
            Framework::Logging::GetLogger("GameContent")->info("server content changed during the session; it applies on the next connect");
        }
    }

    namespace {
        // One picture of the connect screen, read once from <client>/files/connect/. A missing or unreadable
        // file simply leaves the screen without it.
        struct ConnectPicture {
            ID3D11ShaderResourceView *view = nullptr;
            float width                    = 0.0f;
            float height                   = 0.0f;
            bool tried                     = false;

            bool Ready(const wchar_t *name) {
                if (!tried) {
                    tried             = true;
                    auto *renderer    = gApplicationModuleContext.renderDevice;
                    const auto path   = std::filesystem::path(gProjectPath) / L"files" / L"connect" / name;
                    std::error_code ec;
                    if (renderer && renderer->GetDevice() && std::filesystem::exists(path, ec)) {
                        ID3D11Resource *resource = nullptr;
                        if (SUCCEEDED(DirectX::CreateWICTextureFromFile(renderer->GetDevice(), path.c_str(), &resource, &view)) && resource) {
                            ID3D11Texture2D *texture = nullptr;
                            if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&texture))) && texture) {
                                D3D11_TEXTURE2D_DESC desc {};
                                texture->GetDesc(&desc);
                                width  = static_cast<float>(desc.Width);
                                height = static_cast<float>(desc.Height);
                                texture->Release();
                            }
                            resource->Release();
                        }
                        if (!view || width <= 0.0f || height <= 0.0f) {
                            Framework::Logging::GetLogger("Client")->warn("Connect screen picture {} could not be read", path.string());
                            view = nullptr;
                        }
                    }
                }
                return view != nullptr;
            }
        };
        ConnectPicture gConnectLogo;
        ConnectPicture gConnectBackground;
    } // namespace

    void Application::DrawConnectCard() {
        const char *title  = "Connecting";
        std::string detail = fmt::format("{}:{}", GetCurrentState().host, GetCurrentState().port);
        float progress     = -1.0f;
        const auto content = GameContent::Get().GetState();
        if (_contentPending && content == GameContent::State::Working) {
            title    = "Preparing server content";
            detail   = "Unpacking the server's map";
            progress = GameContent::Get().GetProgress();
        }
        else if (_contentPending || content == GameContent::State::RestartRequired) {
            title  = "Restarting the game";
            detail = "This server's map is applied at start; you will be connected again";
        }
        else if (_connectionPhase == Framework::Integrations::Client::ConnectionPhase::Authenticating) {
            title = "Signing in";
        }
        else if (_connectionPhase == Framework::Integrations::Client::ConnectionPhase::Downloading) {
            title = "Downloading server content";
            if (_assetStatus.bytesTotal > 0) {
                progress = _assetStatus.progress;
                detail   = fmt::format("{} / {} MB", _assetStatus.bytesDownloaded >> 20, _assetStatus.bytesTotal >> 20);
                if (_assetStatus.filesTotal > 1) {
                    detail += fmt::format("   file {} of {}", std::min(_assetStatus.filesDownloaded + 1, _assetStatus.filesTotal), _assetStatus.filesTotal);
                }
            }
        }
        else if (_connectionPhase == Framework::Integrations::Client::ConnectionPhase::Starting) {
            title = "Starting";
        }

        const ImVec2 screen = ImGui::GetIO().DisplaySize;
        auto *draw          = ImGui::GetForegroundDrawList();
        draw->AddRectFilled({0, 0}, screen, IM_COL32(9, 8, 7, 255));
        if (gConnectBackground.Ready(L"background.jpg")) {
            // Cover the screen, cropping whichever side overflows, then darken so the text stays readable.
            const float scale = std::max(screen.x / gConnectBackground.width, screen.y / gConnectBackground.height);
            const float u     = screen.x / (gConnectBackground.width * scale) * 0.5f;
            const float v     = screen.y / (gConnectBackground.height * scale) * 0.5f;
            draw->AddImage(static_cast<ImTextureID>(reinterpret_cast<intptr_t>(gConnectBackground.view)), {0, 0}, screen, {0.5f - u, 0.5f - v}, {0.5f + u, 0.5f + v});
            draw->AddRectFilled({0, 0}, screen, IM_COL32(9, 8, 7, 150));
            draw->AddRectFilledMultiColor({0, screen.y * 0.45f}, screen, IM_COL32(9, 8, 7, 0), IM_COL32(9, 8, 7, 0), IM_COL32(9, 8, 7, 235), IM_COL32(9, 8, 7, 235));
        }
        if (gConnectLogo.Ready(L"logo.png")) {
            const float h = screen.y * 0.40f;
            const float w = h * gConnectLogo.width / gConnectLogo.height;
            draw->AddImage(static_cast<ImTextureID>(reinterpret_cast<intptr_t>(gConnectLogo.view)), {screen.x * 0.5f - w * 0.5f, screen.y * 0.13f}, {screen.x * 0.5f + w * 0.5f, screen.y * 0.13f + h});
        }

        ImFont *font         = ImGui::GetFont();
        const float titleSize      = std::max(22.0f, screen.y * 0.036f);
        const float detailSize    = std::max(14.0f, screen.y * 0.02f);
        const float centerX  = screen.x * 0.5f;
        const float top      = screen.y * 0.62f;
        const ImVec2 titleSz = font->CalcTextSizeA(titleSize, FLT_MAX, 0.0f, title);
        draw->AddText(font, titleSize, {centerX - titleSz.x * 0.5f, top}, IM_COL32(232, 221, 200, 255), title);
        const ImVec2 detailSz = font->CalcTextSizeA(detailSize, FLT_MAX, 0.0f, detail.c_str());
        draw->AddText(font, detailSize, {centerX - detailSz.x * 0.5f, top + titleSize * 1.5f}, IM_COL32(170, 160, 142, 255), detail.c_str());

        const float barW = std::min(screen.x * 0.42f, 720.0f);
        const float barH = std::max(4.0f, screen.y * 0.006f);
        const ImVec2 a {centerX - barW * 0.5f, top + titleSize * 1.5f + detailSize * 2.2f};
        const ImVec2 b {a.x + barW, a.y + barH};
        draw->AddRectFilled(a, b, IM_COL32(60, 54, 46, 255), barH * 0.5f);
        if (progress >= 0.0f) {
            draw->AddRectFilled(a, {a.x + barW * std::clamp(progress, 0.0f, 1.0f), b.y}, IM_COL32(196, 160, 84, 255), barH * 0.5f);
        }
        else {
            // No figure to show: a short bar that travels, so the screen is visibly alive.
            const float t = static_cast<float>(std::fmod(ImGui::GetTime() * 0.6, 1.0));
            const float w = barW * 0.22f;
            const float x = a.x + (barW - w) * (0.5f - 0.5f * std::cos(t * 6.2831853f));
            draw->AddRectFilled({x, a.y}, {x + w, b.y}, IM_COL32(196, 160, 84, 255), barH * 0.5f);
        }
    }

    void Application::DrawNotice() {
        if (_notice.empty()) {
            return;
        }
        const double now = ImGui::GetTime();
        if (_noticeSince < 0.0) {
            _noticeSince = now;
        }
        const float age = static_cast<float>(now - _noticeSince);
        if (age > 120.0f) {
            _notice.clear();
            return;
        }
        const float alpha    = std::clamp(std::min(age / 0.3f, (120.0f - age) / 1.5f), 0.0f, 1.0f);
        const auto a8        = [alpha](int value) { return static_cast<int>(static_cast<float>(value) * alpha); };
        const ImVec2 screen  = ImGui::GetIO().DisplaySize;
        auto *draw           = ImGui::GetForegroundDrawList();
        ImFont *font         = ImGui::GetFont();
        const float titleSize = std::max(20.0f, screen.y * 0.028f);
        const float textSize  = std::max(15.0f, screen.y * 0.02f);
        const float pad       = textSize * 1.4f;
        const float width     = std::min(screen.x * 0.5f, 820.0f);
        const char *title     = "Disconnected from the server";
        const ImVec2 textSz   = font->CalcTextSizeA(textSize, FLT_MAX, width - pad * 2.0f, _notice.c_str());
        const float height    = pad * 2.0f + titleSize * 1.5f + textSz.y;
        const ImVec2 min {screen.x * 0.5f - width * 0.5f, screen.y * 0.84f - height};
        const ImVec2 max {min.x + width, min.y + height};
        draw->AddRectFilled(min, max, IM_COL32(14, 12, 10, a8(238)), 6.0f);
        draw->AddRectFilled(min, {max.x, min.y + 3.0f}, IM_COL32(196, 160, 84, a8(255)));
        draw->AddText(font, titleSize, {min.x + pad, min.y + pad}, IM_COL32(232, 221, 200, a8(255)), title);
        draw->AddText(font, textSize, {min.x + pad, min.y + pad + titleSize * 1.5f}, IM_COL32(190, 180, 160, a8(255)), _notice.c_str(), nullptr, width - pad * 2.0f);
    }

    void Application::OnConnectionClosed() {
        // Keep the reason for the main menu: what unpacking the content reported, else what the server said.
        _notice      = !_connectError.empty() ? _connectError : GetLastDisconnectionReason();
        _noticeSince = -1.0;
        _connectError.clear();
        if (_contentPending) {
            GameContent::Get().Cancel(); // nobody waits for this unpack any more
        }
        _contentPending = false;
        _stateMachine->RequestNextState(States::StateIds::SessionDisconnection);
        Framework::Logging::GetLogger(FRAMEWORK_INNER_NETWORKING)->info("Connection lost!");
    }

    void Application::OnChatMessageReceived(const Framework::Networking::RPC::ChatMessage &msg) {
        if (_chat) {
            _chat->AddMessage(msg.text);
            Framework::Logging::GetLogger("chat")->trace(msg.text);
        }
    }

    void Application::InitNetworkingMessages() {
        InitRPCs();

        // Register the client entity types (ClientHuman/ClientVehicle) and their RPC handlers.
        Modules::Human::Install();
        Modules::Vehicle::Install();

        Framework::Logging::GetLogger(FRAMEWORK_INNER_NETWORKING)->info("Networking messages registered!");
    }

    void Application::PimpMyImGUI() {
        ImVec4 *colors                         = ImGui::GetStyle().Colors;
        colors[ImGuiCol_Text]                  = ImVec4(1.00f, 1.00f, 1.00f, 1.00f);
        colors[ImGuiCol_TextDisabled]          = ImVec4(0.50f, 0.50f, 0.50f, 1.00f);
        colors[ImGuiCol_WindowBg]              = ImVec4(0.06f, 0.06f, 0.06f, 0.94f);
        colors[ImGuiCol_ChildBg]               = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
        colors[ImGuiCol_PopupBg]               = ImVec4(0.08f, 0.08f, 0.08f, 0.94f);
        colors[ImGuiCol_Border]                = ImVec4(0.43f, 0.43f, 0.50f, 0.50f);
        colors[ImGuiCol_BorderShadow]          = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
        colors[ImGuiCol_FrameBg]               = ImVec4(0.72f, 0.00f, 0.00f, 0.54f);
        colors[ImGuiCol_FrameBgHovered]        = ImVec4(0.90f, 0.00f, 0.00f, 0.40f);
        colors[ImGuiCol_FrameBgActive]         = ImVec4(0.83f, 0.00f, 0.00f, 0.67f);
        colors[ImGuiCol_TitleBg]               = ImVec4(0.04f, 0.04f, 0.04f, 1.00f);
        colors[ImGuiCol_TitleBgActive]         = ImVec4(0.41f, 0.03f, 0.03f, 1.00f);
        colors[ImGuiCol_TitleBgCollapsed]      = ImVec4(0.00f, 0.00f, 0.00f, 0.51f);
        colors[ImGuiCol_MenuBarBg]             = ImVec4(0.18f, 0.18f, 0.18f, 1.00f);
        colors[ImGuiCol_ScrollbarBg]           = ImVec4(0.02f, 0.02f, 0.02f, 0.53f);
        colors[ImGuiCol_ScrollbarGrab]         = ImVec4(0.22f, 0.00f, 0.01f, 1.00f);
        colors[ImGuiCol_ScrollbarGrabHovered]  = ImVec4(0.55f, 0.00f, 0.00f, 1.00f);
        colors[ImGuiCol_ScrollbarGrabActive]   = ImVec4(0.78f, 0.00f, 0.00f, 1.00f);
        colors[ImGuiCol_CheckMark]             = ImVec4(1.00f, 1.00f, 1.00f, 1.00f);
        colors[ImGuiCol_SliderGrab]            = ImVec4(0.88f, 0.24f, 0.24f, 1.00f);
        colors[ImGuiCol_SliderGrabActive]      = ImVec4(0.98f, 0.26f, 0.26f, 1.00f);
        colors[ImGuiCol_Button]                = ImVec4(0.70f, 0.00f, 0.00f, 0.40f);
        colors[ImGuiCol_ButtonHovered]         = ImVec4(0.61f, 0.01f, 0.09f, 1.00f);
        colors[ImGuiCol_ButtonActive]          = ImVec4(0.78f, 0.02f, 0.02f, 1.00f);
        colors[ImGuiCol_Header]                = ImVec4(0.75f, 0.00f, 0.00f, 0.31f);
        colors[ImGuiCol_HeaderHovered]         = ImVec4(0.78f, 0.00f, 0.00f, 0.80f);
        colors[ImGuiCol_HeaderActive]          = ImVec4(0.86f, 0.00f, 0.00f, 1.00f);
        colors[ImGuiCol_Separator]             = ImVec4(0.43f, 0.43f, 0.50f, 0.50f);
        colors[ImGuiCol_SeparatorHovered]      = ImVec4(0.10f, 0.40f, 0.75f, 0.78f);
        colors[ImGuiCol_SeparatorActive]       = ImVec4(0.10f, 0.40f, 0.75f, 1.00f);
        colors[ImGuiCol_ResizeGrip]            = ImVec4(0.98f, 0.26f, 0.26f, 0.20f);
        colors[ImGuiCol_ResizeGripHovered]     = ImVec4(0.98f, 0.26f, 0.26f, 0.67f);
        colors[ImGuiCol_ResizeGripActive]      = ImVec4(0.98f, 0.26f, 0.26f, 0.95f);
        colors[ImGuiCol_Tab]                   = ImVec4(0.42f, 0.00f, 0.00f, 0.86f);
        colors[ImGuiCol_TabHovered]            = ImVec4(0.98f, 0.26f, 0.26f, 0.80f);
        colors[ImGuiCol_TabActive]             = ImVec4(0.67f, 0.01f, 0.01f, 1.00f);
        colors[ImGuiCol_TabUnfocused]          = ImVec4(0.23f, 0.00f, 0.00f, 0.97f);
        colors[ImGuiCol_TabUnfocusedActive]    = ImVec4(0.36f, 0.00f, 0.00f, 1.00f);
        colors[ImGuiCol_PlotLines]             = ImVec4(0.61f, 0.61f, 0.61f, 1.00f);
        colors[ImGuiCol_PlotLinesHovered]      = ImVec4(1.00f, 0.43f, 0.35f, 1.00f);
        colors[ImGuiCol_PlotHistogram]         = ImVec4(0.90f, 0.70f, 0.00f, 1.00f);
        colors[ImGuiCol_PlotHistogramHovered]  = ImVec4(1.00f, 0.60f, 0.00f, 1.00f);
        colors[ImGuiCol_TableHeaderBg]         = ImVec4(0.19f, 0.19f, 0.20f, 1.00f);
        colors[ImGuiCol_TableBorderStrong]     = ImVec4(0.31f, 0.31f, 0.35f, 1.00f);
        colors[ImGuiCol_TableBorderLight]      = ImVec4(0.23f, 0.23f, 0.25f, 1.00f);
        colors[ImGuiCol_TableRowBg]            = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
        colors[ImGuiCol_TableRowBgAlt]         = ImVec4(1.00f, 1.00f, 1.00f, 0.06f);
        colors[ImGuiCol_TextSelectedBg]        = ImVec4(0.55f, 0.02f, 0.02f, 0.35f);
        colors[ImGuiCol_DragDropTarget]        = ImVec4(1.00f, 1.00f, 0.00f, 0.90f);
        colors[ImGuiCol_NavHighlight]          = ImVec4(0.62f, 0.01f, 0.01f, 1.00f);
        colors[ImGuiCol_NavWindowingHighlight] = ImVec4(1.00f, 1.00f, 1.00f, 0.70f);
        colors[ImGuiCol_NavWindowingDimBg]     = ImVec4(0.80f, 0.80f, 0.80f, 0.20f);
        colors[ImGuiCol_ModalWindowDimBg]      = ImVec4(0.80f, 0.80f, 0.80f, 0.35f);

        ImGui::GetStyle().FrameRounding            = 0.5f;
        ImGui::GetStyle().WindowRounding           = 0.5f;
        ImGui::GetStyle().WindowMenuButtonPosition = ImGuiDir_Right;
        ImGui::GetStyle().WindowTitleAlign         = {0.5f, 0.5f};
    }

    void Application::UpdateCursorStyle() {
        const auto mainView = GetWebManager()->GetView(GetMainMenuViewId());
        if (!mainView || !mainView->HasFocus()) {
            return;
        }

        // Map CEF cursor type to ImGui cursor (software cursor rendered by ImGui)
        switch (mainView->GetCursorType()) {
        case CT_HAND:
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            break;
        case CT_IBEAM:
            ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
            break;
        case CT_EASTWESTRESIZE:
        case CT_COLUMNRESIZE:
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            break;
        case CT_NORTHSOUTHRESIZE:
        case CT_ROWRESIZE:
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
            break;
        case CT_NORTHWESTSOUTHEASTRESIZE:
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNWSE);
            break;
        case CT_NORTHEASTSOUTHWESTRESIZE:
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNESW);
            break;
        case CT_MOVE:
        case CT_GRAB:
        case CT_GRABBING:
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
            break;
        case CT_NOTALLOWED:
        case CT_NODROP:
            ImGui::SetMouseCursor(ImGuiMouseCursor_NotAllowed);
            break;
        default:
            ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
            break;
        }
    }

    void Application::ProcessLockControls(bool lock) {
        Game::Helpers::Controls::Lock(lock);

        GetImGUI()->ShowCursor(lock);
    }

    void Application::LockControls(bool lock) {
        if (lock) {
            if (_lockControlsCounter == 0) {
                ProcessLockControls(true);
            }

            _lockControlsCounter++;
        }
        else {
            _lockControlsCounter = std::max(--_lockControlsCounter, 0);

            if (_lockControlsCounter == 0) {
                ProcessLockControls(false);

                // Reset bypass
                _lockControlsBypassed = false;
            }
        }
    }

    void Application::ToggleLockControlsBypass() {
        if (!AreControlsLocked()) {
            Framework::Logging::GetLogger("Application")->error("[ToggleLockControlsBypass] Controls are not locked.");
            return;
        }

        ProcessLockControls(_lockControlsBypassed);
        _lockControlsBypassed = !_lockControlsBypassed;
    }

    uint64_t Application::GetLocalPlayerID() {
        return _localPlayer ? _localPlayer->GetNetworkID() : 0;
    }

    MafiaNet::PeerGuid Application::GetLocalPlayerOwnerID() {
        return _localPlayer ? _localPlayer->ownerGUID : MafiaNet::PeerGuid {};
    }

    void Application::InitRPCs() {
        auto *net = GetNetworkingEngine()->GetNetworkClient();
        auto *rpc = net->GetRPC();
        // RPCs received from the server. (Chat is handled by the framework client instance.)
        rpc->RegisterSlot(net->ResolveIdentifier(Shared::RPC::kSetEnvironment), &OnSetEnvironment, nullptr, 0);
    }

    std::string gProjectPath;
} // namespace MafiaMP::Core
