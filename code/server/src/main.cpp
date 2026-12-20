#include "core/server.h"

#include "shared/content/game_content_policy.h"
#include "shared/version.h"

#include <logging/logger.h>

int main(int argc, char **argv) {
    Framework::Integrations::Server::InstanceOptions opts;
    opts.bindHost      = "0.0.0.0";
    opts.bindPort      = 27015;
    opts.webBindHost   = "0.0.0.0";
    opts.webBindPort   = 27016;
    opts.maxPlayers    = 10;
    opts.modName       = "MafiaMP";
    opts.modSlug       = "mafiamp_server";
    opts.gameName      = "Mafia: Definitive Edition";
    opts.gameVersion   = "3168979183";
    opts.modVersion    = MafiaMP::Version::rel;
#ifdef MAFIAMP_RPC_IDENTIFIER_SALT
    opts.rpcIdentifierSalt = MAFIAMP_RPC_IDENTIFIER_SALT;
#endif
    opts.bindPassword  = "";
    opts.enableSignals = true;
    opts.bindSecretKey = "qskdnkjsqndq12312312qsdqsds";

    opts.services.masterlistUrl = "https://masterlist.mafia.mp";

    // Resources may ship game files in a `gamefiles/` folder; clients download and mount them on connect.
    opts.assetPakPolicy = std::make_shared<MafiaMP::Shared::Content::GameContentPolicy>();

    opts.argc = argc;
    opts.argv = argv;

    MafiaMP::Server server;
    if (const auto result = server.Init(opts); !result) {
        Framework::Logging::GetLogger(FRAMEWORK_INNER_SERVER)->error("Failed to start server: {}", result.GetError().message);
        return 1;
    }
    server.Run();
    server.Shutdown();
    return 0;
}
