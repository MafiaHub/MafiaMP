#include "server.h"

#include "core/builtins/builtins.h"
#include "core/builtins/chat.h"
#include "core/builtins/human.h"
#include "core/builtins/player.h"
#include "core/builtins/vehicle.h"

#include "shared/entities/human_entity.h"
#include "shared/entities/register_entities.h"
#include "shared/entities/vehicle_entity.h"
#include "shared/rpc/ids.h"

#include <core_modules.h>
#include <logging/logger.h>
#include <integrations/server/scripting/module.h>
#include <networking/network_server.h>
#include <networking/replication/replication_manager.h>

#include <scripting/builtins/builtins.h>
#include <scripting/node_engine.h>
#include <scripting/resource/resource_manager.h>

#include <mafianet/bit_stream.h>
#include <mafianet/string.h>
#include <v8pp/convert.hpp>

#include <glm/glm.hpp>

#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <vector>

namespace MafiaMP {
    namespace {
        // Default human skin/spawn-profile until the game assigns one.
        constexpr uint64_t kDefaultSkin = 335218123840277515ULL;

        Framework::Networking::Replication::ReplicationManager *Replication() {
            return Framework::CoreModules::GetReplication();
        }

        // Resolve the human a connection looks through (its avatar).
        Shared::Entities::HumanEntity *ViewerHuman(MafiaNet::PeerGuid guid) {
            auto *repl = Replication();
            return repl ? dynamic_cast<Shared::Entities::HumanEntity *>(repl->GetViewer(guid)) : nullptr;
        }

        template <typename T>
        T *ResolveEntity(uint64_t networkId) {
            auto *repl = Replication();
            return repl ? dynamic_cast<T *>(repl->GetEntityByNetworkID(networkId)) : nullptr;
        }

        // How far from a vehicle a player may be and still claim one of its seats. A seated player
        // reports the car's position, one getting in stands at its door; the margin covers a parked
        // car the server last saw before somebody's physics pushed it.
        constexpr float kMaxSeatClaimDistance = 20.0f;

        // Whether a player's human still reports this seat of this vehicle, from close enough to it.
        bool ClaimsSeat(const Shared::Entities::HumanEntity *human, Shared::Entities::VehicleEntity *vehicle, int seat) {
            if (!human || human->ownerGUID == MafiaNet::UNASSIGNED_PEER_GUID || seat < 0 || seat >= Shared::Entities::VehicleEntity::kMaxSeats) {
                return false;
            }
            const auto &claim = human->data.carPassenger;
            return claim.carId == vehicle->GetNetworkID() && claim.seatId == seat && glm::distance(human->position, vehicle->position) <= kMaxSeatClaimDistance;
        }

        // --- Raw RPC4 event handlers ---

        // Wire: <shooter NetworkID><aimPos><aimDir><unk0><unk1>. Relayed to everyone but the shooter.
        void OnHumanShoot(MafiaNet::BitStream *bs, MafiaNet::Packet *packet, void *) {
            uint64_t shooterId = 0;
            glm::vec3 aimPos {}, aimDir {};
            bool unk0 = false, unk1 = false;
            bs->Read(shooterId);
            bs->Read(aimPos);
            bs->Read(aimDir);
            bs->Read(unk0);
            bs->Read(unk1);

            auto *net = static_cast<Framework::Networking::NetworkServer *>(Framework::CoreModules::GetNetworkPeer());
            if (!net) {
                return;
            }
            MafiaNet::BitStream out;
            out.Write(shooterId);
            out.Write(aimPos);
            out.Write(aimDir);
            out.Write(unk0);
            out.Write(unk1);
            net->SignalExcept(Shared::RPC::kHumanShoot, out, packet->guid);
        }

        // Wire: <shooter NetworkID><unk0>. Relayed to everyone but the shooter.
        void OnHumanReload(MafiaNet::BitStream *bs, MafiaNet::Packet *packet, void *) {
            uint64_t shooterId = 0;
            int unk0           = 0;
            bs->Read(shooterId);
            bs->Read(unk0);

            auto *net = static_cast<Framework::Networking::NetworkServer *>(Framework::CoreModules::GetNetworkPeer());
            if (!net) {
                return;
            }
            MafiaNet::BitStream out;
            out.Write(shooterId);
            out.Write(unk0);
            net->SignalExcept(Shared::RPC::kHumanReload, out, packet->guid);
        }

        // Wire: <human NetworkID><animation state hash>. The attacker is the sender's own human; relayed to everyone else.
        void OnHumanMelee(MafiaNet::BitStream *bs, MafiaNet::Packet *packet, void *) {
            uint64_t claimedId = 0, state = 0;
            if (!bs->Read(claimedId) || !bs->Read(state)) {
                return;
            }
            auto *net   = static_cast<Framework::Networking::NetworkServer *>(Framework::CoreModules::GetNetworkPeer());
            auto *human = ViewerHuman(MafiaNet::ToPeerGuid(packet->guid));
            if (!net || !human) {
                return;
            }
            MafiaNet::BitStream out;
            out.Write(human->GetNetworkID());
            out.Write(state);
            net->SignalExcept(Shared::RPC::kHumanMelee, out, packet->guid);
        }

        // Wire: <human NetworkID><count uint8><descriptor hash>... The owner is the sender's own human; relayed to everyone else.
        void OnHumanDescriptors(MafiaNet::BitStream *bs, MafiaNet::Packet *packet, void *) {
            uint64_t claimedId = 0;
            uint8_t count      = 0;
            if (!bs->Read(claimedId) || !bs->Read(count) || count > 32) {
                return;
            }
            std::vector<uint64_t> hashes(count);
            for (auto &hash : hashes) {
                if (!bs->Read(hash)) {
                    return;
                }
            }
            auto *net   = static_cast<Framework::Networking::NetworkServer *>(Framework::CoreModules::GetNetworkPeer());
            auto *human = ViewerHuman(MafiaNet::ToPeerGuid(packet->guid));
            if (!net || !human) {
                return;
            }
            MafiaNet::BitStream out;
            out.Write(human->GetNetworkID());
            out.Write(count);
            for (const auto hash : hashes) {
                out.Write(hash);
            }
            net->SignalExcept(Shared::RPC::kHumanDescriptors, out, packet->guid);
        }

        // Wire: empty. The dying player is resolved from the sender.
        void OnHumanDeath(MafiaNet::BitStream *, MafiaNet::Packet *packet, void *) {
            if (auto *human = ViewerHuman(MafiaNet::ToPeerGuid(packet->guid))) {
                Scripting::Player::EventPlayerDied(human->GetNetworkID());
            }
        }

        // Wire: <vehicle NetworkID><seatIndex>.
        void OnVehiclePlayerEnter(MafiaNet::BitStream *bs, MafiaNet::Packet *packet, void *) {
            uint64_t vehicleId = 0;
            int seatIndex      = 0;
            bs->Read(vehicleId);
            bs->Read(seatIndex);

            auto *player  = ViewerHuman(MafiaNet::ToPeerGuid(packet->guid));
            auto *vehicle = ResolveEntity<Shared::Entities::VehicleEntity>(vehicleId);
            if (!player || !vehicle) {
                return;
            }
            // Seats come from the replicated carPassenger (Server::SyncVehicleSeats); this only
            // raises the script event.
            Scripting::Vehicle::EventVehiclePlayerEnter(vehicleId, player->GetNetworkID(), seatIndex);
        }

        // Wire: <vehicle NetworkID>.
        void OnVehiclePlayerLeave(MafiaNet::BitStream *bs, MafiaNet::Packet *packet, void *) {
            uint64_t vehicleId = 0;
            bs->Read(vehicleId);

            auto *player  = ViewerHuman(MafiaNet::ToPeerGuid(packet->guid));
            auto *vehicle = ResolveEntity<Shared::Entities::VehicleEntity>(vehicleId);
            if (!player || !vehicle) {
                return;
            }
            Scripting::Vehicle::EventVehiclePlayerLeave(vehicleId, player->GetNetworkID());
        }

        // Wire: <modelName>.
        void OnSpawnCar(MafiaNet::BitStream *bs, MafiaNet::Packet *, void *) {
            MafiaNet::RakString modelName;
            if (!bs->Read(modelName)) {
                return;
            }
            auto *engine = Replication();
            if (!engine) {
                return;
            }
            if (auto *vehicle = dynamic_cast<Shared::Entities::VehicleEntity *>(engine->CreateEntity(Shared::Entities::VehicleTypeId()))) {
                vehicle->modelName       = modelName.C_String();
                vehicle->streaming.range = Shared::Entities::VehicleEntity::kStreamRange;
            }
        }
    } // namespace

    void Server::PostInit() {
        _serverRef = this;

        // Handles crossing into a resource are rebuilt in its isolate; without these, ours
        // arrive there as the Framework's Player and Entity. Bases before derived classes.
        Framework::Scripting::Builtins::RegisterHandleTransfer<Scripting::Human>("MafiaMP::Human");
        Framework::Scripting::Builtins::RegisterHandleTransfer<Scripting::Player>("MafiaMP::Player");
        Framework::Scripting::Builtins::RegisterHandleTransfer<Scripting::Vehicle>("MafiaMP::Vehicle");

        // Register the replicated entity types so the server can construct them.
        Shared::Entities::RegisterEntities();

        if (auto *repl = Framework::CoreModules::GetReplication()) {
            // Mafia is Z-up (the nametag lifts a head position by adding to z), so relevance has to
            // be measured on the XY ground plane; on the default XZ plane it compares altitudes
            // instead of distances. The margin keeps a car pacing a player at the edge of its range
            // from constructing and destroying once per tick, and the look-ahead leans interest down
            // the road being driven so the model loader gets its head start.
            repl->SetInterestGroundPlaneXY(true);
            repl->SetInterestStreamOutMargin(50.0f);
            repl->SetInterestLookaheadSeconds(1.0f);
            repl->SetInterestRebuildInterval(100);

            // Humans get no budget: the server caps at 10 players, so any cap that could bind would
            // be hiding people. Vehicles are script-spawnable without bound, so they get the cap.
            repl->SetInterestBudget(Shared::Entities::VehicleEntity::kTypeName, Shared::Entities::VehicleEntity::kInterestBudget);
        }

        InitNetworkingMessages();
    }

    void Server::PostUpdate() {
        SyncVehicleSeats();
    }

    void Server::SyncVehicleSeats() {
        auto *repl = Replication();
        if (!repl) {
            return;
        }

        // The seat comes from each player's replicated carPassenger, not from the enter RPC: that
        // one names the door the player used, so entering from the passenger side reports seat 1
        // while the game seats the player behind the wheel. Only players report seats, so only
        // their avatars are walked, and they are collected before any entity is resolved.
        _seatClaimants.clear();
        repl->ForEachViewer([this](MafiaNet::PeerGuid, Framework::Networking::Replication::NetworkEntity *entity) {
            auto *human = dynamic_cast<Shared::Entities::HumanEntity *>(entity);
            if (human && human->data.carPassenger.carId != 0) {
                _seatClaimants.push_back(human);
            }
        });

        // Free every seat its holder no longer claims: it left, switched seat, moved away or is gone.
        for (const uint64_t vehicleId : _seatedVehicles) {
            auto *vehicle = ResolveEntity<Shared::Entities::VehicleEntity>(vehicleId);
            if (!vehicle) {
                continue;
            }
            for (int seat = 0; seat < Shared::Entities::VehicleEntity::kMaxSeats; ++seat) {
                const uint64_t holderId = vehicle->seats[seat];
                if (holderId != 0 && !ClaimsSeat(ResolveEntity<Shared::Entities::HumanEntity>(holderId), vehicle, seat)) {
                    vehicle->seats[seat] = 0;
                }
            }
        }

        // Seat each claimant in the seat it reports if that seat is free. A seat stays with the
        // player holding it, so a client claiming an occupied driver seat cannot take the car over.
        for (Shared::Entities::HumanEntity *human : _seatClaimants) {
            const auto &claim = human->data.carPassenger;
            auto *vehicle     = ResolveEntity<Shared::Entities::VehicleEntity>(claim.carId);
            if (!vehicle || !ClaimsSeat(human, vehicle, claim.seatId) || vehicle->seats[claim.seatId] != 0) {
                continue;
            }
            vehicle->seats[claim.seatId] = human->GetNetworkID();
            _seatedVehicles.insert(claim.carId);
        }

        // The driver's client simulates the vehicle; without a driver it goes back to the server.
        // Only vehicles this seated are touched, so whatever else assigns an owner is left alone.
        for (auto it = _seatedVehicles.begin(); it != _seatedVehicles.end();) {
            auto *vehicle = ResolveEntity<Shared::Entities::VehicleEntity>(*it);
            if (!vehicle) {
                it = _seatedVehicles.erase(it);
                continue;
            }

            auto *driver          = vehicle->seats[0] != 0 ? ResolveEntity<Shared::Entities::HumanEntity>(vehicle->seats[0]) : nullptr;
            const auto driverGuid = driver ? driver->ownerGUID : MafiaNet::UNASSIGNED_PEER_GUID;
            if (vehicle->ownerGUID != driverGuid) {
                vehicle->SetOwner(driverGuid);
            }

            bool occupied = false;
            for (const uint64_t holderId : vehicle->seats) {
                occupied = occupied || holderId != 0;
            }
            it = occupied ? std::next(it) : _seatedVehicles.erase(it);
        }
    }

    void Server::PreShutdown() {}

    // Bridge framework chat into the gamemode's scripting events (the framework parses and resolves
    // the sender; we surface it to JS with the mod's Player handle).
    void Server::OnChatMessage(uint64_t senderId, const std::string &text) {
        Scripting::Chat::EventChatMessage(senderId, text);
    }

    void Server::OnChatCommand(uint64_t senderId, const std::string &text, const std::string &command, const std::vector<std::string> &args) {
        Scripting::Chat::EventChatCommand(senderId, text, command, args);
    }

    void Server::SetWeatherSet(const std::string &weatherSet) {
        _environment.weatherSet = weatherSet;
        SendEnvironment(MafiaNet::UNASSIGNED_RAKNET_GUID, true);
    }

    void Server::SetDayTimeHours(float dayTimeHours) {
        _environment.dayTimeHours = dayTimeHours;
        SendEnvironment(MafiaNet::UNASSIGNED_RAKNET_GUID, true);
    }

    void Server::SendEnvironment(MafiaNet::RakNetGUID target, bool broadcast) const {
        auto *net = GetNetworkingEngine()->GetNetworkServer();
        if (!net) {
            return;
        }
        // Wire: <optional weatherSet><optional dayTimeHours>
        MafiaNet::BitStream bs;
        const std::optional<MafiaNet::RakString> weather(MafiaNet::RakString(_environment.weatherSet.c_str()));
        const std::optional<float> dayTime(_environment.dayTimeHours);
        bs.Write(weather.has_value());
        if (weather) {
            bs.Write(*weather);
        }
        bs.Write(dayTime.has_value());
        if (dayTime) {
            bs.Write(*dayTime);
        }
        net->GetRPC()->Signal(net->ResolveIdentifier(Shared::RPC::kSetEnvironment), &bs, MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered, 0, target, broadcast, false);
    }

    void Server::InitNetworkingMessages() {
        InitRPCs();
    }

    void Server::OnPlayerConnect(const Framework::Integrations::Server::PlayerConnectionData &info) {
        auto *engine = Replication();
        auto *net    = GetNetworkingEngine()->GetNetworkServer();
        auto *repl   = net ? net->GetReplicationManager() : nullptr;
        if (!engine || !repl) {
            return;
        }

        // Create the player's avatar, own it, populate its spawn metadata, and make it this
        // connection's viewer.
        auto *human = dynamic_cast<Shared::Entities::HumanEntity *>(engine->CreateEntity(Shared::Entities::HumanTypeId()));
        if (!human) {
            return;
        }
        human->ownerGUID       = info.guid;
        human->modelHash       = kDefaultSkin;
        human->nickname        = info.nickname;
        human->playerIndex     = info.playerIndex;
        human->streaming.range = Shared::Entities::HumanEntity::kStreamRange;
        repl->SetViewer(info.guid, human);

        SendEnvironment(MafiaNet::ToGuid(info.guid), false);
        Scripting::Player::EventPlayerConnected(human->GetNetworkID());
    }

    void Server::OnPlayerDisconnect(MafiaNet::PeerGuid guid) {
        if (auto *human = ViewerHuman(guid)) {
            Scripting::Player::EventPlayerDisconnected(human->GetNetworkID());
        }
    }

    void Server::InitRPCs() {
        auto *net = GetNetworkingEngine()->GetNetworkServer();
        auto *rpc = net->GetRPC();
        // Gameplay RPCs received from clients.
        rpc->RegisterSlot(net->ResolveIdentifier(Shared::RPC::kHumanShoot), &OnHumanShoot, nullptr, 0);
        rpc->RegisterSlot(net->ResolveIdentifier(Shared::RPC::kHumanReload), &OnHumanReload, nullptr, 0);
        rpc->RegisterSlot(net->ResolveIdentifier(Shared::RPC::kHumanDeath), &OnHumanDeath, nullptr, 0);
        rpc->RegisterSlot(net->ResolveIdentifier(Shared::RPC::kHumanMelee), &OnHumanMelee, nullptr, 0);
        rpc->RegisterSlot(net->ResolveIdentifier(Shared::RPC::kHumanDescriptors), &OnHumanDescriptors, nullptr, 0);
        rpc->RegisterSlot(net->ResolveIdentifier(Shared::RPC::kVehiclePlayerEnter), &OnVehiclePlayerEnter, nullptr, 0);
        rpc->RegisterSlot(net->ResolveIdentifier(Shared::RPC::kVehiclePlayerLeave), &OnVehiclePlayerLeave, nullptr, 0);
        rpc->RegisterSlot(net->ResolveIdentifier(Shared::RPC::kSpawnCar), &OnSpawnCar, nullptr, 0);
    }

    v8::Local<v8::Value> Server::WrapScriptPlayer(v8::Isolate *isolate, uint64_t networkId) {
        // Events.onClient handlers get our Player, like every other player event does.
        try {
            Scripting::Player::GetClass(isolate);
            return v8pp::class_<Scripting::Player>::create_object(isolate, networkId);
        }
        catch (const std::exception &) {
            return Instance::WrapScriptPlayer(isolate, networkId);
        }
    }

    void Server::PostScriptInit() {
        // Every resource runs in an isolate of its own: drop our class wrappers before the
        // isolate goes away, or they leak and a reused isolate address resolves a stale one.
        auto *scripting = GetScriptingModule();
        auto *engine    = scripting ? scripting->GetEngine() : nullptr;
        if (!engine) {
            Framework::Logging::GetLogger(FRAMEWORK_INNER_SERVER)->warn("No scripting engine: script class wrappers will not be dropped with their isolates");
            return;
        }
        engine->AddRuntimeDisposingListener([](v8::Isolate *isolate) {
            Scripting::Vehicle::UnregisterIsolate(isolate);
            Scripting::Player::UnregisterIsolate(isolate);
            Scripting::Human::UnregisterIsolate(isolate);
        });
    }

    void Server::ModuleRegister(Framework::Scripting::Engine *engine) {
        auto *nodeEngine = dynamic_cast<Framework::Scripting::NodeEngine *>(engine);
        if (!nodeEngine) {
            return;
        }

        v8::Isolate *isolate = nodeEngine->GetIsolate();
        v8::Locker locker(isolate);
        v8::Isolate::Scope isolateScope(isolate);
        v8::HandleScope handleScope(isolate);
        v8::Local<v8::Context> context = nodeEngine->GetContext();
        v8::Context::Scope contextScope(context);

        MafiaMP::Scripting::Builtins::Register(isolate, context->Global());
    }
} // namespace MafiaMP
