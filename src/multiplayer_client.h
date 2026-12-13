#pragma once

#include "io/network/streamSocket.h"
#include "Updatable.h"
#include "multiplayer_server.h"
#include "networkAudioStream.h"
#include "timer.h"
#include "ecs/entity.h"

#include <stdint.h>
#include <thread>

class GameClient;
class MultiplayerObject;

extern P<GameClient> game_client;

class GameClient : public Updatable
{
    // If the server doesn't send us any data for this many seconds, send a
    // packet to see if it's still there.
    constexpr static float HEARTBEAT_TIME = 0.5f;
    // If the server doesn't send us any data for this long, disconnect.
    constexpr static float NO_DATA_DISCONNECT_TIME = 20.0f;
    // If the socket doesn't reach the connected state, time out and disconnect.
    constexpr static float CONNECT_TIMEOUT = 15.0f;
    // Outgoing packets are queued and flushed this often, at most, in seconds.
    constexpr static float SEND_INTERVAL = 0.05f; // 20Hz
public:
    std::vector<sp::ecs::Entity> entity_mapping;

    enum Status
    {
        Connecting,
        Authenticating,
        WaitingForPassword,
        Connected,
        Disconnected
    };

    enum class DisconnectReason : uint8_t
    {
        None = 0,
        FailedToConnect,
        VersionMismatch,
        BadCredentials,
        TimedOut,
        ClosedByServer, // Normal termination.
        Unknown
    };
private:
    int version_number;
    sp::io::network::Address server;

    std::unique_ptr<sp::io::network::StreamSocket> socket;
    std::unordered_map<int32_t, P<MultiplayerObject> > objectMap;
    int32_t client_id;
    Status status;
    sp::SystemTimer no_data_timeout;
    sp::SystemTimer heartbeat_timer;
    sp::SystemStopwatch connect_time;
    sp::SystemStopwatch last_send_time;
    NetworkAudioStreamManager audio_stream_manager;

    DisconnectReason disconnect_reason{ DisconnectReason::Unknown };
public:
    GameClient(int version_number, sp::io::network::Address server, int port_nr = DEFAULT_SERVER_PORT);
    // Connect using an already-created transport (for example a WebSocket
    // stream in a browser build). Takes ownership of the socket.
    GameClient(int version_number, std::unique_ptr<sp::io::network::StreamSocket> socket);
#ifdef STEAMSDK
    GameClient(int version_number, uint64_t steam_id);
#endif
    virtual ~GameClient();

    P<MultiplayerObject> getObjectById(int32_t id);
    virtual void update(float delta) override;

    int32_t getClientId() { return client_id; }
    Status getStatus() { return status; }
    DisconnectReason getDisconnectReason() const { return disconnect_reason; }

    void sendPacket(sp::io::DataBuffer& packet);

    void sendPassword(string password);
};
