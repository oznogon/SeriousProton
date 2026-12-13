#pragma once

#include "io/network/udpSocket.h"
#include "io/network/tcpSocket.h"
#include "io/network/streamSocket.h"
#include "io/network/tcpListener.h"
#ifndef __EMSCRIPTEN__
#include "io/http/websocketServer.h"
#endif
#ifdef STEAMSDK
#include "io/network/steamP2PListener.h"
#endif
#include "Updatable.h"
#include "stringImproved.h"
#include "networkAudioStream.h"
#include "timer.h"

#include <stdint.h>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#include <atomic>
#include <functional>

static const int DEFAULT_SERVER_PORT = 35666;
// Key to verify that the server is a SeriousProton server.
static const int MULTIPLAYER_VERIFICATION_NUMBER = 0x2fab3f0f;

class GameServer;
class MultiplayerObject;

extern P<GameServer> game_server;

class GameServer : public Updatable
{
public:
    enum class MasterServerState
    {
        Disabled,
        Registering,
        Success,
        FailedToReachMasterServer,
        FailedPortForwarding,
    };

private:
    sp::SystemStopwatch last_update_time;
    sp::SystemTimer keep_alive_send_timer;
    sp::io::network::UdpSocket broadcast_listen_socket;

    sp::io::network::TcpListener listen_socket;
    std::unique_ptr<sp::io::network::TcpSocket> new_socket;
#ifndef __EMSCRIPTEN__
    std::unique_ptr<sp::io::http::WebsocketListener> websocket_listener;
#endif
#ifdef STEAMSDK
    sp::io::network::SteamP2PListener listen_steam;
#endif
    string server_name;
    int listen_port;
    int version_number;
    string server_password;

    int sendDataCounter;
    int sendDataCounterPerClient;
    float sendDataRate;
    float sendDataRatePerClient;
    float update_run_time;

    float lastGameSpeed;
    float broadcast_server_delay;

    bool collect_network_stats = false;
    sp::SystemTimer multiplayer_stats_dump_timer;
    std::unordered_map<string, int> multiplayer_stats;
    std::unordered_map<string, int> last_network_stats_snapshot;

    bool collect_packet_sizes = false;
    std::map<string, int> current_packet_sizes;
    std::map<string, int> last_packet_sizes;
    uint32_t packet_size_tick_counter = 0;

    enum EClientReceiveState
    {
        CRS_Auth,
        CRS_Main,
        CRS_Command
    };
    struct ClientInfo
    {
        std::unique_ptr<sp::io::network::StreamSocket> socket;
        int32_t client_id;
        int32_t command_client_id = 0;
        EClientReceiveState receive_state;
        int32_t command_object_id = 0;
        sp::SystemStopwatch round_trip_start_time;
        // Wall-clock timestamp of the last packet received from this client.
        // Used to drop dead browser/WebSocket sessions that never deliver a
        // FIN (killed tab, sleeping laptop, stale proxy connection).
        sp::SystemStopwatch last_receive_time;
        // True for the outbound link this server opens to a relay/proxy.
        // Idle relays must not be reaped as dead clients.
        bool proxy_link = false;
        int32_t ping = 0;
        std::vector<int32_t> proxy_ids;
        std::vector<std::pair<std::vector<uint8_t>, float>> delayed_packets;
    };
    int32_t nextclient_id;
    std::vector<ClientInfo> client_list;
    std::unordered_map<int32_t, std::unordered_set<int32_t>> voice_targets;
    NetworkAudioStreamManager audio_stream_manager;

    int32_t nextObjectId;
    std::unordered_map<int32_t, P<MultiplayerObject> > objectMap;

    std::vector<uint32_t> ecs_entity_version;

    string master_server_url;
    std::thread master_server_update_thread;
    std::atomic<sp::io::network::TcpSocket*> master_server_http_socket{nullptr};
    MasterServerState master_server_state = MasterServerState::Disabled;

    string proxy_registry_url;
    string proxy_registry_password;
    int32_t proxy_registry_assigned_port = 0;
    sp::SystemTimer proxy_registry_heartbeat_timer;
public:
    bool simulate_high_latency = false;
    bool simulate_random_latency = false;
    GameServer(string server_name, int versionNumber, int listenPort = DEFAULT_SERVER_PORT);
    virtual ~GameServer();

    void connectToProxy(sp::io::network::Address address, int port = DEFAULT_SERVER_PORT);

#ifndef __EMSCRIPTEN__
    // Start the native WebSocket endpoint used by browser clients. `origins`
    // is a comma-separated allowlist; empty only accepts localhost/native.
    bool startWebsocketListener(int port, const string& origins = "");
#endif

    virtual void destroy() override;

    P<MultiplayerObject> getObjectById(int32_t id);
    virtual void update(float delta) override;
    inline float getSendDataRate() { return sendDataRate; }
    inline float getSendDataRatePerClient() { return sendDataRatePerClient; }
    inline float getUpdateTime() { return update_run_time; }

    void setCollectNetworkStats(bool enable);

    // Per-tick packet sizes (bytes per client) by component, for the debug packet graph.
    using PacketSizes = std::map<string, int>;
    void setCollectPacketSizes(bool enable)
    {
        collect_packet_sizes = enable;
        if (!enable)
        {
            current_packet_sizes.clear();
            last_packet_sizes.clear();
        }
    }
    bool isCollectingPacketSizes() const { return collect_packet_sizes; }
    const PacketSizes& getPacketSizes() const { return last_packet_sizes; }
    uint32_t getPacketSizeTick() const { return packet_size_tick_counter; }

    int getClientCount();
    std::vector<std::pair<int32_t, int32_t>> getClientPings();
    const std::unordered_map<string, int>& getNetworkStatsSnapshot() { return last_network_stats_snapshot; }

    string getServerName() { return server_name; }
    void setServerName(string name) { server_name = name; }

    void registerOnMasterServer(string master_server_url);
    void registerOnProxyRegistry(string registry_url, string password);
    MasterServerState getMasterServerState() { return master_server_state; }
    void stopMasterServerRegistry();
    void setPassword(string password);

    void startAudio(int32_t client_id, int32_t target_identifier);
    void gotAudioPacket(int32_t client_id, const unsigned char* packet, int packet_size);
    void stopAudio(int32_t client_id);
    void sendAudioPacketFrom(int32_t client_id, sp::io::DataBuffer& packet);
private:
    void newClientConnection(std::unique_ptr<sp::io::network::StreamSocket> socket);
    void registerObject(P<MultiplayerObject> obj);
    void broadcastServerCommandFromObject(int32_t id, sp::io::DataBuffer& packet);
    void keepAliveAll();
    void sendAll(sp::io::DataBuffer& packet);

    void generateCreatePacketFor(P<MultiplayerObject> obj, sp::io::DataBuffer& packet);
    void generateDeletePacketFor(int32_t id, sp::io::DataBuffer& packet);

    void replicateInitialData(std::function<void(sp::io::DataBuffer&)> send_packet);
    void handleNewClient(ClientInfo& info);
    void handleNewProxy(ClientInfo& info, int32_t temp_id);

    void runMasterServerUpdateThread();
    void sendProxyRegistryHeartbeat();
    void sendProxyRegistryDeregister();

    void addNetworkStat(const string& name, int bytes);
    void handleBroadcastUDPSocket(float delta);

    friend class MultiplayerObject;
public:
    virtual void onNewClient(int32_t client_id) {}
    virtual void onDisconnectClient(int32_t client_id) {}
    virtual std::unordered_set<int32_t> onVoiceChat(int32_t client_id, int32_t target_identifier);
};
