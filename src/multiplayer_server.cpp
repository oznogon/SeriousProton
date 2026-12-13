#include "multiplayer_server.h"
#include "multiplayer_client.h"
#include "multiplayer_internal.h"
#include "multiplayer.h"
#include "engine.h"
#include "ecs/entity.h"
#include "ecs/multiplayer.h"

#include "io/http/request.h"
#include "random.h"

#ifdef STEAMSDK
#include "io/network/steamP2PSocket.h"
#endif

#if defined(__GNUG__) || defined(__clang__)
#include <cxxabi.h>
#endif
#include <typeinfo>
#include <unordered_map>
#include <cstdio>
#include <cstdlib>

// Keep-alive packets are sent every 10 seconds. Allow a generous window so a
// backgrounded browser tab (whose timers are throttled) is not dropped, while
// still reaping dead sessions in under a minute and a half.
static constexpr float client_inactivity_timeout = 90.0f;

static string demangle(const char* mangled_name)
{
    static std::unordered_map<const char*, string> cache;
    auto it = cache.find(mangled_name);
    if (it != cache.end())
        return it->second;
#if defined(__GNUG__) || defined(__clang__)
    int status = 0;
    char* demangled = abi::__cxa_demangle(mangled_name, nullptr, nullptr, &status);
    string result = (status == 0 && demangled) ? string(demangled) : string(mangled_name);
    free(demangled);
#else
    string result(mangled_name);
#endif
    cache[mangled_name] = result;
    return result;
}

// Size of the VLQ length prefix StreamSocket prepends to every queued DataBuffer.
static int packetFramingSize(int packet_size)
{
    return static_cast<int>(sp::io::DataBuffer(uint32_t(packet_size)).getDataSize());
}

#define ADD_MULTIPLAYER_STATS(name, bytes) do { \
    if (collect_network_stats || collect_packet_sizes) { \
        auto _b = (bytes); \
        if (_b) addNetworkStat((name), _b); \
    } \
} while(0)


P<GameServer> game_server;

GameServer::GameServer(string server_name, int version_number, int listen_port)
: server_name(server_name), listen_port(listen_port), version_number(version_number)
{
    SDL_assert(!game_server);
    SDL_assert(!game_client);
    game_server = this;
    lastGameSpeed = engine->getGameSpeed();
    sendDataRate = 0.0f;
    sendDataRatePerClient = 0.0f;
    broadcast_server_delay = 0.0f;
    keep_alive_send_timer.repeat(10);;

    nextObjectId = 1;
    nextclient_id = 1;

    if (!listen_socket.listen(static_cast<uint16_t>(listen_port)))
    {
        LOG(Error, "[sp-gameserver] Failed to listen on TCP port: ", listen_port);
        destroy();
        return;
    }

    LOG(Info, "[sp-gameserver] Game server ready at port ", listen_port);

    listen_socket.setBlocking(false);
    new_socket = std::make_unique<sp::io::network::TcpSocket>();
    if (!broadcast_listen_socket.bind(static_cast<uint16_t>(listen_port)))
        LOG(Error, "[sp-gameserver] Failed to listen on UDP port: ", listen_port);

    if (!broadcast_listen_socket.joinMulticast(666))
        LOG(Error, "[sp-gameserver] Failed to join multicast group for local server discovery.");

    broadcast_listen_socket.setBlocking(false);
#ifdef STEAMSDK
    if (!listen_steam.listen())
        LOG(Error, "[sp-gameserver] Failed to listen for Steam P2P connections.");
#endif
    if (collect_network_stats)
        multiplayer_stats_dump_timer.repeat(1.0f);
}

GameServer::~GameServer()
{
    destroy();
}

#ifndef __EMSCRIPTEN__
bool GameServer::startWebsocketListener(int port, const string& origins)
{
    auto listener = std::make_unique<sp::io::http::WebsocketListener>();
    if (!listener->listen(port, "/ee", "ee-v1"))
    {
        LOG(Error, "[sp-gameserver] Failed to listen for WebSocket clients on port ", port);
        return false;
    }
    listener->setOriginAllowlist(origins);
    const int bound_port = listener->getPort();
    websocket_listener = std::move(listener);
    LOG(Info, "[sp-gameserver] WS_READY port=", bound_port);
    return true;
}
#endif

void GameServer::connectToProxy(sp::io::network::Address address, int port)
{
    auto socket = std::make_unique<sp::io::network::TcpSocket>();
    LOG(Info, "[sp-gameserver] Connecting to proxy: ", address.getHumanReadable()[0]);
    if (!socket->connect(address, port))
    {
        LOG(Error, "[sp-gameserver] Failed to connect to proxy.");
        return;
    }

    ClientInfo info;
    socket->setBlocking(false);
    socket->setDelay(false);
    info.socket = std::move(socket);
    info.client_id = nextclient_id;
    info.receive_state = CRS_Auth;
    info.proxy_link = true;
    nextclient_id++;
    {
        sp::io::DataBuffer packet;
        packet << CMD_SERVER_CONNECT_TO_PROXY;
        info.socket->send(packet);
    }
    {
        sp::io::DataBuffer packet;
        packet << CMD_REQUEST_AUTH << int32_t(version_number) << bool(server_password != "");
        info.socket->send(packet);
    }
    LOG(Info, "[sp-gameserver] New proxy connection: ", info.client_id, " waiting for authentication.");
    client_list.push_back(std::move(info));
}

void GameServer::addNetworkStat(const string& name, int bytes)
{
    if (collect_network_stats)
        multiplayer_stats[name] += bytes;
    if (collect_packet_sizes)
        current_packet_sizes[name] += bytes;
}

void GameServer::setCollectNetworkStats(bool enable)
{
    collect_network_stats = enable;
    if (enable)
    {
        multiplayer_stats.clear();
        multiplayer_stats_dump_timer.repeat(1.0f);
    }
    else
        multiplayer_stats_dump_timer.stop();
}

void GameServer::destroy()
{
#ifndef __EMSCRIPTEN__
    websocket_listener.reset();
#endif
    proxy_registry_url = "";
    sendProxyRegistryDeregister();

    master_server_url = "";
    if (auto* s = master_server_http_socket.load())
    {
        s->shutdown();
        s->close();
        master_server_update_thread.join();
    }

    client_list.clear();
    objectMap.clear();

    listen_socket.close();
    broadcast_listen_socket.close();
#ifdef STEAMSDK
    listen_steam.close();
#endif

    Updatable::destroy();
}

P<MultiplayerObject> GameServer::getObjectById(int32_t id)
{
    if (objectMap.find(id) != objectMap.end())
        return objectMap[id];
    return NULL;
}

void GameServer::update(float /*gameDelta*/)
{
    sp::SystemStopwatch update_run_time_clock;    //Clock used to measure how much time this update cycle is costing us.

     // Cap server updates even if the sim runs at higher FPS.
    if (last_update_time.get() < 0.05f /* 20 Hz */) return;

    //Calculate our own delta, as we want wall-time delta, the gameDelta can be modified by the current game speed (could even be 0 on pause)
    float delta = last_update_time.restart();

    sendDataCounter = 0;
    sendDataCounterPerClient = 0;

    if (lastGameSpeed != engine->getGameSpeed())
    {
        lastGameSpeed = engine->getGameSpeed();
        sp::io::DataBuffer packet;
        packet << CMD_SET_GAME_SPEED << lastGameSpeed;
        sendAll(packet);
        ADD_MULTIPLAYER_STATS("CMD:SET_GAME_SPEED", packet.getDataSize());
    }

    //Replicate ECS data, we send this as one big packet so ECS state is always consistent on the client.
    sp::io::DataBuffer ecs_packet;
    ecs_packet << CMD_ECS_UPDATE;
    auto empty_ecs_packet_size = ecs_packet.getDataSize();
    //  For each entity, check which version number we last transmitted and if it is changed, transmit creation/deletion of entities.
    ecs_entity_version.resize(sp::ecs::Entity::entity_version.size(), std::numeric_limits<uint32_t>::max());
    for(uint32_t index=0; index<sp::ecs::Entity::entity_version.size(); index++) {
        if (ecs_entity_version[index] != sp::ecs::Entity::entity_version[index]) {
            if (!(ecs_entity_version[index] & sp::ecs::Entity::destroyed_flag)) {
                ecs_packet << CMD_ECS_ENTITY_DESTROY << index;
                for(auto& ecsrb : sp::ecs::MultiplayerReplication::list) {
                    ecsrb->onEntityDestroyed(index);
                }
            }
            ecs_entity_version[index] = sp::ecs::Entity::entity_version[index];
            if (!(ecs_entity_version[index] & sp::ecs::Entity::destroyed_flag))
                ecs_packet << CMD_ECS_ENTITY_CREATE << index << ecs_entity_version[index];
        }
    }
    auto ecs_entity_size = ecs_packet.getDataSize();
    //  For each component type, check which components are added/changed/deleted and send that over.
    if (!client_list.empty()) {
        for(auto& ecsrb : sp::ecs::MultiplayerReplication::list) {
            auto pre_size = ecs_packet.getDataSize();
            ecsrb->update(ecs_packet);
            ADD_MULTIPLAYER_STATS("ECS:UPDATE:" + demangle(typeid(*ecsrb).name()), ecs_packet.getDataSize() - pre_size);
        }
        if (ecs_packet.getDataSize() > empty_ecs_packet_size) {
            sendAll(ecs_packet);
            ADD_MULTIPLAYER_STATS("ECS:HEADER", empty_ecs_packet_size);
            ADD_MULTIPLAYER_STATS("ECS:ENTITY", ecs_entity_size - empty_ecs_packet_size);
        }
    }

    std::vector<int32_t> delList;
    for(std::unordered_map<int32_t, P<MultiplayerObject> >::iterator i=objectMap.begin(); i != objectMap.end(); i++)
    {
        int id = i->first;
        P<MultiplayerObject> obj = i->second;
        if (obj)
        {
            if (!obj->replicated)
            {
                obj->replicated = true;

                sp::io::DataBuffer packet;
                generateCreatePacketFor(obj, packet);
                //Call the isChanged function for each replication info, so the prev_data is updated.
                for(unsigned int n=0; n<obj->memberReplicationInfo.size(); n++)
                    obj->memberReplicationInfo[n].isChangedFunction(obj->memberReplicationInfo[n].ptr, &obj->memberReplicationInfo[n].prev_data);
                sendAll(packet);
                ADD_MULTIPLAYER_STATS(obj->multiplayerClassIdentifier + "::CREATE", packet.getDataSize());
            }
            sp::io::DataBuffer packet;
            packet << CMD_UPDATE_VALUE;
            packet << int32_t(obj->multiplayerObjectId);
            int overhead = packet.getDataSize();
            int cnt = 0;
            for(unsigned int n=0; n<obj->memberReplicationInfo.size(); n++)
            {
                if (obj->memberReplicationInfo[n].update_timeout > 0.0f)
                {
                    obj->memberReplicationInfo[n].update_timeout -= delta;
                }else{
                    if ((obj->memberReplicationInfo[n].isChangedFunction)(obj->memberReplicationInfo[n].ptr, &obj->memberReplicationInfo[n].prev_data))
                    {
                        int packet_size = packet.getDataSize();
                        packet << int16_t(n);
                        (obj->memberReplicationInfo[n].sendFunction)(obj->memberReplicationInfo[n].ptr, packet);
                        cnt++;
                        if (collect_network_stats || collect_packet_sizes)
                        {
#ifdef DEBUG
                            string _member_name = obj->multiplayerClassIdentifier + "::" + obj->memberReplicationInfo[n].name;
#else
                            string _member_name = obj->multiplayerClassIdentifier + "::" + "member_" + string(n);
#endif
                            ADD_MULTIPLAYER_STATS(_member_name, packet.getDataSize() - packet_size);
                        }

                        obj->memberReplicationInfo[n].update_timeout = obj->memberReplicationInfo[n].update_delay;
                    }
                }
            }
            if (cnt > 0)
            {
                sendAll(packet);
                ADD_MULTIPLAYER_STATS(obj->multiplayerClassIdentifier + "::OVERHEAD", overhead);
            }
        }else{
            delList.push_back(id);
        }
    }
    for(unsigned int n=0; n<delList.size(); n++)
    {
        sp::io::DataBuffer packet;
        generateDeletePacketFor(delList[n], packet);
        sendAll(packet);
        ADD_MULTIPLAYER_STATS("???::DELETE", packet.getDataSize());
        objectMap.erase(delList[n]);
    }

    handleBroadcastUDPSocket(delta);

    if (proxy_registry_heartbeat_timer.isExpired())
        sendProxyRegistryHeartbeat();

    if (listen_socket.accept(*new_socket))
    {
        new_socket->setBlocking(false);
        new_socket->setDelay(false);
        newClientConnection(std::move(new_socket));
        new_socket = std::make_unique<sp::io::network::TcpSocket>();
    }
#ifndef __EMSCRIPTEN__
    if (websocket_listener)
    {
        auto websocket_socket = websocket_listener->accept();
        if (websocket_socket)
            newClientConnection(std::move(websocket_socket));
    }
#endif
#ifdef STEAMSDK
    auto steam_socket = listen_steam.accept();
    if (steam_socket)
        newClientConnection(std::move(steam_socket));
#endif

    for(unsigned int n=0; n<client_list.size(); n++)
    {
        sp::io::DataBuffer packet;
        while(client_list[n].socket && client_list[n].socket->receive(packet))
        {
            client_list[n].last_receive_time.restart();
            switch(client_list[n].receive_state)
            {
            case CRS_Auth:
                {
                    command_t command;
                    packet >> command;
                    switch(command)
                    {
                    case CMD_SERVER_CONNECT_TO_PROXY:
                        client_list[n].socket->close();
                        client_list[n].socket = NULL;
                        break;
                    case CMD_REQUEST_AUTH:
                        break;
                    case CMD_CLIENT_SEND_AUTH:
                        {
                            int32_t client_version;
                            string client_password;
                            packet >> client_version >> client_password;

                            if (version_number == client_version || version_number == 0 || client_version == 0)
                            {
                                if (server_password == "" || client_password == server_password)
                                {
                                    client_list[n].receive_state = CRS_Main;
                                    handleNewClient(client_list[n]);
                                }
                                // Wrong password, send a new auth request so
                                // the client knows the password was not accepted.
                                else
                                {
                                    sp::io::DataBuffer auth_request_packet;
                                    auth_request_packet << CMD_REQUEST_AUTH << int32_t(version_number) << bool(server_password != "");
                                    client_list[n].socket->queue(auth_request_packet);
                                }
                            }
                            else
                            {
                                LOG(Error, "[sp-gameserver] ", n, ":Client version mismatch: ", version_number, " != ", client_version);
                                client_list[n].socket->close();
                                client_list[n].socket = NULL;
                            }
                            break;
                        }
                        break;
                    case CMD_ALIVE_RESP:
                        {
                            client_list[n].ping = static_cast<int32_t>(client_list[n].round_trip_start_time.get() * 1000.0f);
                        }
                        break;
                    default:
                        LOG(Error, "[sp-gameserver] Unknown command from client while authenticating: ", command);
                        client_list[n].socket->close();
                        client_list[n].socket = NULL;
                        break;
                    }
                }
                break;
            case CRS_Main:
                {
                    command_t command;
                    packet >> command;
                    switch(command)
                    {
                    case CMD_NEW_PROXY_CLIENT:
                        {
                            int32_t temp_id = 0;
                            packet >> temp_id;
                            handleNewProxy(client_list[n], temp_id);
                        }
                        break;
                    case CMD_DEL_PROXY_CLIENT:
                        {
                            int32_t client_id = 0;
                            packet >> client_id;
                            for(auto id : client_list[n].proxy_ids)
                            {
                                if (id == client_id)
                                {
                                    onDisconnectClient(client_id);
                                }
                            }
                            client_list[n].proxy_ids.erase(std::remove_if(client_list[n].proxy_ids.begin(), client_list[n].proxy_ids.end(), [client_id](int32_t id) {return id == client_id;}), client_list[n].proxy_ids.end());
                        }
                        break;
                    case CMD_CLIENT_COMMAND:
                        packet >> client_list[n].command_object_id;
                        client_list[n].command_client_id = client_list[n].client_id;
                        client_list[n].receive_state = CRS_Command;
                        break;
                    case CMD_PROXY_CLIENT_COMMAND:
                        {
                            int32_t client_id = 0;
                            packet >> client_list[n].command_object_id >> client_id;
                            client_list[n].command_client_id = client_list[n].client_id;
                            for(auto id : client_list[n].proxy_ids)
                                if (id == client_id)
                                    client_list[n].command_client_id = client_id;
                            client_list[n].receive_state = CRS_Command;
                        }
                        break;
                    case CMD_AUDIO_COMM_START:
                        {
                            int32_t target_identifier = 0;
                            int32_t client_id = 0;
                            packet >> client_id >> target_identifier;
                            if (client_id == client_list[n].client_id)
                            {
                                startAudio(client_id, target_identifier);
                            }
                            else
                            {
                                for(auto id : client_list[n].proxy_ids)
                                    if (id == client_id)
                                        startAudio(client_id, target_identifier);
                            }
                        }
                        break;
                    case CMD_AUDIO_COMM_DATA:
                        if (packet.getDataSize() > sizeof(int32_t) + sizeof(command_t))
                        {
                            int32_t client_id;
                            packet >> client_id;

                            const unsigned char* ptr = reinterpret_cast<const unsigned char*>(packet.getData());
                            ptr += sizeof(int32_t) + sizeof(command_t);
                            if (client_id == client_list[n].client_id)
                            {
                                gotAudioPacket(client_id, ptr, static_cast<int>(packet.getDataSize()) - sizeof(int32_t) - sizeof(command_t));
                            }
                            else
                            {
                                for(auto id : client_list[n].proxy_ids)
                                    if (id == client_id)
                                        gotAudioPacket(client_id, ptr, static_cast<int>(packet.getDataSize()) - sizeof(int32_t) - sizeof(command_t));
                            }
                        }
                        break;
                    case CMD_AUDIO_COMM_STOP:
                        {
                            int32_t client_id;
                            packet >> client_id;
                            if (client_id == client_list[n].client_id)
                            {
                                stopAudio(client_id);
                            }
                            else
                            {
                                for(auto id : client_list[n].proxy_ids)
                                    if (id == client_id)
                                        stopAudio(client_id);
                            }
                        }
                        break;
                    case CMD_ALIVE_RESP:
                        {
                            client_list[n].ping = static_cast<int32_t>(client_list[n].round_trip_start_time.get() * 1000.0f);
                        }
                        break;
                    case CMD_ALIVE:
                        {
                            sp::io::DataBuffer response_packet;
                            response_packet << CMD_ALIVE_RESP;
                            client_list[n].socket->queue(response_packet);
                        }
                        break;
                    default:
                        LOG(Error, "[sp-gameserver] Unknown command from client: ", command);
                    }
                }
                break;
            case CRS_Command:
                if (objectMap.find(client_list[n].command_object_id) != objectMap.end() && objectMap[client_list[n].command_object_id])
                    objectMap[client_list[n].command_object_id]->onReceiveClientCommand(client_list[n].command_client_id, packet);
                client_list[n].receive_state = CRS_Main;
                break;
            }
        }
        if (client_list[n].socket != NULL && engine)
        {
            float now = engine->getElapsedTime();
            auto& delayed = client_list[n].delayed_packets;
            for (auto it = delayed.begin(); it != delayed.end(); )
            {
                if (it->second <= now)
                {
                    sp::io::DataBuffer p;
                    p.appendRaw(it->first.data(), it->first.size());
                    client_list[n].socket->queue(p);
                    it = delayed.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            client_list[n].socket->sendSendQueue();
        }
        // Reap direct connections that stopped sending anything (keep-alive
        // replies are sent every 10s). This covers browser sessions and
        // half-open WebSocket/proxy connections that never deliver a close
        // frame. Leave authenticated proxy links alone: an idle proxy is not a
        // dead client and usually reconnects its own downstream clients.
        if (client_list[n].socket && client_list[n].receive_state != CRS_Auth
            && !client_list[n].proxy_link
            && client_list[n].last_receive_time.get() > client_inactivity_timeout)
        {
            LOG(Info, "[sp-gameserver] Client ", client_list[n].client_id, " timed out after ",
                int(client_inactivity_timeout), "s without traffic.");
            client_list[n].socket->close();
        }
        if (client_list[n].socket == NULL || client_list[n].socket->getState() == sp::io::network::StreamSocket::State::Closed)
        {
            if (client_list[n].socket)
            {
                for(auto id : client_list[n].proxy_ids)
                    onDisconnectClient(id);
                onDisconnectClient(client_list[n].client_id);
            }
            client_list.erase(client_list.begin() + n);
            n--;
        }
    }


    if (keep_alive_send_timer.isExpired())
    {
        keepAliveAll();
    }

    float dataPerSecond = float(sendDataCounter) / delta;
    sendDataRate = sendDataRate * (1.f - delta) + dataPerSecond * delta;
    dataPerSecond = float(sendDataCounterPerClient) / delta;
    sendDataRatePerClient = sendDataRatePerClient * (1.f - delta) + dataPerSecond * delta;

    if (collect_network_stats && multiplayer_stats_dump_timer.isExpired())
    {
        last_network_stats_snapshot = multiplayer_stats;
        multiplayer_stats.clear();
    }
    last_packet_sizes = current_packet_sizes;
    current_packet_sizes.clear();
    packet_size_tick_counter++;
    update_run_time = update_run_time_clock.get();
}

int GameServer::getClientCount()
{
    int count = 0;
    for (auto& client : client_list)
        if (client.receive_state == CRS_Main) count++;

    return count;
}

std::vector<std::pair<int32_t, int32_t>> GameServer::getClientPings()
{
    std::vector<std::pair<int32_t, int32_t>> result;
    for (auto& client : client_list)
    {
        if (client.receive_state == CRS_Main)
            result.push_back({client.client_id, client.ping});
    }

    return result;
}

void GameServer::replicateInitialData(std::function<void(sp::io::DataBuffer&)> send_packet)
{
    // Replicate ECS data. We send this as one big packet so ECS state is
    // always consistent on the client.
    sp::io::DataBuffer ecs_packet;
    ecs_packet << CMD_ECS_UPDATE;
    auto empty_initial_ecs_size = ecs_packet.getDataSize();

    // For each entity, check which version number we last transmitted. If it
    // changed, transmit creation/deletion of entities.
    for (uint32_t index=0; index<ecs_entity_version.size(); index++)
    {
        if (!(ecs_entity_version[index] & sp::ecs::Entity::destroyed_flag))
            ecs_packet << CMD_ECS_ENTITY_CREATE << index << ecs_entity_version[index];
    }

    ADD_MULTIPLAYER_STATS("INITIAL:ECS:ENTITY", static_cast<int>(ecs_packet.getDataSize()) - static_cast<int>(empty_initial_ecs_size));

    // For each component type, send all existing components.
    for (auto& ecsrb : sp::ecs::MultiplayerReplication::list)
    {
        auto pre_size = ecs_packet.getDataSize();
        ecsrb->sendAll(ecs_packet);
        ADD_MULTIPLAYER_STATS("INITIAL:ECS:UPDATE:" + demangle(typeid(*ecsrb).name()), ecs_packet.getDataSize() - pre_size);
    }

    sendDataCounter += ecs_packet.getDataSize();
    send_packet(ecs_packet);
    ADD_MULTIPLAYER_STATS("INITIAL:ECS:HEADER", empty_initial_ecs_size);
    ADD_MULTIPLAYER_STATS("TRANSPORT:FRAMING", packetFramingSize(ecs_packet.getDataSize()));

    // On a new client, first create all existing objects and update all values.
    for (std::unordered_map<int32_t, P<MultiplayerObject> >::iterator i=objectMap.begin(); i != objectMap.end(); i++)
    {
        P<MultiplayerObject> obj = i->second;
        if (obj && obj->replicated)
        {
            sp::io::DataBuffer packet;
            generateCreatePacketFor(obj, packet);

            sendDataCounter += packet.getDataSize();
            send_packet(packet);
            ADD_MULTIPLAYER_STATS(obj->multiplayerClassIdentifier + "::CREATE:INITIAL", packet.getDataSize());
            ADD_MULTIPLAYER_STATS("TRANSPORT:FRAMING", packetFramingSize(packet.getDataSize()));
        }
    }
}

void GameServer::handleNewClient(ClientInfo& info)
{
    {
        sp::io::DataBuffer packet;
        packet << CMD_SET_CLIENT_ID << info.client_id;
        info.socket->queue(packet);
        ADD_MULTIPLAYER_STATS("INITIAL:HANDSHAKE", packet.getDataSize());
        ADD_MULTIPLAYER_STATS("TRANSPORT:FRAMING", packetFramingSize(packet.getDataSize()));
    }
    {
        sp::io::DataBuffer packet;
        packet << CMD_SET_GAME_SPEED << lastGameSpeed;
        info.socket->queue(packet);
        ADD_MULTIPLAYER_STATS("INITIAL:HANDSHAKE", packet.getDataSize());
        ADD_MULTIPLAYER_STATS("TRANSPORT:FRAMING", packetFramingSize(packet.getDataSize()));
    }

    onNewClient(info.client_id);
    replicateInitialData([&](auto& packet) {
        info.socket->queue(packet);
    });
}

void GameServer::handleNewProxy(ClientInfo& info, int32_t temp_id)
{
    info.proxy_ids.push_back(nextclient_id);
    {
        sp::io::DataBuffer packet;
        packet << CMD_SET_PROXY_CLIENT_ID << temp_id << nextclient_id;
        info.socket->queue(packet);
        ADD_MULTIPLAYER_STATS("INITIAL:HANDSHAKE", packet.getDataSize());
        ADD_MULTIPLAYER_STATS("TRANSPORT:FRAMING", packetFramingSize(packet.getDataSize()));
        nextclient_id++;
    }
    {
        sp::io::DataBuffer packet;
        packet << CMD_SET_GAME_SPEED << lastGameSpeed;
        info.socket->queue(packet);
        ADD_MULTIPLAYER_STATS("INITIAL:HANDSHAKE", packet.getDataSize());
        ADD_MULTIPLAYER_STATS("TRANSPORT:FRAMING", packetFramingSize(packet.getDataSize()));
    }

    sp::io::DataBuffer target_packet;
    target_packet << CMD_PROXY_TO_CLIENTS << info.proxy_ids.back();

    onNewClient(info.proxy_ids.back());
    replicateInitialData([&](auto& packet) {
        info.socket->queue(target_packet);
        info.socket->queue(packet);
        ADD_MULTIPLAYER_STATS("INITIAL:PROXY_TARGET", target_packet.getDataSize());
        ADD_MULTIPLAYER_STATS("TRANSPORT:FRAMING", packetFramingSize(target_packet.getDataSize()));
    });
}


void GameServer::handleBroadcastUDPSocket(float delta)
{
    sp::io::network::Address recvAddress;
    int recvPort;
    sp::io::DataBuffer recvPacket;
    if (broadcast_listen_socket.receive(recvPacket, recvAddress, recvPort))
    {
        // We do not care about what we received. Reply that we live!
        sp::io::DataBuffer sendPacket;
        sendPacket << int32_t(MULTIPLAYER_VERIFICATION_NUMBER) << int32_t(version_number) << server_name;
        broadcast_listen_socket.send(sendPacket, recvAddress, recvPort);
    }

    if (broadcast_server_delay > 0.0f)
        broadcast_server_delay -= delta;
    else
    {
        broadcast_server_delay = 5.0f;

        sp::io::DataBuffer sendPacket;
        sendPacket << int32_t(MULTIPLAYER_VERIFICATION_NUMBER) << int32_t(version_number) << server_name;
        broadcast_listen_socket.sendMulticast(sendPacket, 666, listen_port + 1);
        broadcast_listen_socket.sendBroadcast(sendPacket, listen_port + 1);
    }
}

void GameServer::newClientConnection(std::unique_ptr<sp::io::network::StreamSocket> socket)
{
    ClientInfo info;
    info.socket = std::move(socket);
    info.client_id = nextclient_id;
    info.receive_state = CRS_Auth;
    nextclient_id++;
    {
        sp::io::DataBuffer packet;
        packet << CMD_REQUEST_AUTH << int32_t(version_number) << bool(server_password != "");
        info.socket->queue(packet);
    }
    LOG(Info, "[sp-gameserver] New connection ", info.client_id, " is waiting for authentication.");
    client_list.push_back(std::move(info));
}

void GameServer::registerObject(P<MultiplayerObject> obj)
{
    // Note that at this point in the object's construction, the dynamic type is
    // only MultiplayerObject. This is because in C++, the object doesn't become
    // its final subclass until the constructor completes.
    obj->multiplayerObjectId = nextObjectId;
    obj->replicated = false;
    nextObjectId++;

    objectMap[obj->multiplayerObjectId] = obj;
}

void GameServer::setPassword(string password)
{
    server_password = password;
}

void GameServer::generateCreatePacketFor(P<MultiplayerObject> obj, sp::io::DataBuffer& packet)
{
    packet << CMD_CREATE << obj->multiplayerObjectId << obj->multiplayerClassIdentifier;

    for (unsigned int n = 0; n < obj->memberReplicationInfo.size(); n++)
    {
        packet << int16_t(n);
        (obj->memberReplicationInfo[n].sendFunction)(obj->memberReplicationInfo[n].ptr, packet);
    }
}

void GameServer::generateDeletePacketFor(int32_t id, sp::io::DataBuffer& packet)
{
    packet << CMD_DELETE << id;
}

void GameServer::broadcastServerCommandFromObject(int32_t id, sp::io::DataBuffer& packet)
{
    sp::io::DataBuffer p;
    p << CMD_SERVER_COMMAND << id;
    auto header_size = p.getDataSize();
    p.appendRaw(packet.getData(), packet.getDataSize());
    auto obj = getObjectById(id);
    ADD_MULTIPLAYER_STATS("SERVER_COMMAND:" + (obj ? obj->multiplayerClassIdentifier : string("UNKNOWN")), p.getDataSize() - header_size);
    ADD_MULTIPLAYER_STATS("SERVER_COMMAND:OVERHEAD", header_size);
    sendAll(p);
}

void GameServer::keepAliveAll()
{
    sp::io::DataBuffer packet;
    packet << CMD_ALIVE;
    ADD_MULTIPLAYER_STATS("CMD:ALIVE", packet.getDataSize());
    ADD_MULTIPLAYER_STATS("TRANSPORT:FRAMING", packetFramingSize(packet.getDataSize()));
    sendDataCounterPerClient += packet.getDataSize();
    for (auto& client : client_list)
    {
        if (client.socket)
        {
            client.round_trip_start_time.restart();
            client.socket->queue(packet);
        }
    }
}

void GameServer::sendAll(sp::io::DataBuffer& packet)
{
    ADD_MULTIPLAYER_STATS("TRANSPORT:FRAMING", packetFramingSize(packet.getDataSize()));
    sendDataCounterPerClient += packet.getDataSize();
    for (auto& client : client_list)
    {
        if (client.receive_state != CRS_Auth && client.socket)
        {
            // Optionally simulate high latency on clients by queuing and
            // delaying packets. High (250ms) and random (0-250ms) lag can
            // stack when both are enabled.
            if (simulate_high_latency || simulate_random_latency)
            {
                float delay = 0.0f;
                if (simulate_high_latency) delay += 0.25f;
                if (simulate_random_latency) delay += random(0.0f, 0.25f);
                std::vector<uint8_t> data(
                    static_cast<const uint8_t*>(packet.getData()),
                    static_cast<const uint8_t*>(packet.getData()) + packet.getDataSize()
                );
                client.delayed_packets.push_back({
                    std::move(data),
                    engine->getElapsedTime() + delay
                });
            }
            // Otherwise, just queue packets as they're generated.
            else client.socket->queue(packet);
        }
    }
}

void GameServer::registerOnMasterServer(string master_url)
{
    stopMasterServerRegistry();
    this->master_server_url = master_url;
    master_server_update_thread = std::thread(&GameServer::runMasterServerUpdateThread, this);
}

void GameServer::stopMasterServerRegistry()
{
    this->master_server_url = "";
    if (master_server_update_thread.joinable())
        master_server_update_thread.join();
}

void GameServer::runMasterServerUpdateThread()
{
    master_server_state = MasterServerState::Disabled;

    // Barest minimum validation of the registry server's URL.
    if (!master_server_url.startswith("http://"))
    {
        LOG(Error, "[sp-gameserver] Registry server URL ", master_server_url, " doesn't start with \"http://\".");
        return;
    }
    string hostname = master_server_url.substr(7);

    int path_start = hostname.find("/");
    if (path_start < 0)
    {
        LOG(Error, "[sp-gameserver] Registry server URL ", master_server_url, " doesn't have a URI after the hostname.");
        return;
    }

    int port = 80;
    int port_start = hostname.find(":");
    string uri = hostname.substr(path_start);
    // If a port is attached to the hostname, parse it out.
    // No validation is performed.
    if (port_start >= 0)
    {
        port = hostname.substr(port_start + 1, path_start).toInt();
        hostname = hostname.substr(0, port_start);
    }
    else hostname = hostname.substr(0, path_start);

    LOG(Info, "[sp-gameserver] Registering this game server to the registry server at ", master_server_url);

    master_server_state = MasterServerState::Registering;
    sp::io::http::Request http(hostname, port);
    http.setHeader("Content-Type", "application/x-www-form-urlencoded");
    master_server_http_socket = &http.getSocket();

    while (!isDestroyed() && master_server_url != "")
    {
        auto response = http.post(uri, "port=" + string(listen_port) + "&name=" + server_name + "&version=" + string(version_number));

        // Log any errors returned by the registry server.
        if (response.status != 200)
        {
            LOG(Warning, "[sp-gameserver] Failed to register at registry server ", master_server_url, " (status ", response.status, ").");
            master_server_state = MasterServerState::FailedToReachMasterServer;
        }
        else if (response.body != "OK")
        {
            LOG(Warning, "[sp-gameserver] Registry server ", master_server_url, " reported an error upon registering this game server: ", response.body);
            master_server_state = MasterServerState::FailedPortForwarding;
        }
        else master_server_state = MasterServerState::Success;

        for (int n = 0; n < 60 && !isDestroyed() && master_server_url != ""; n++)
            std::this_thread::sleep_for(std::chrono::duration<float>(1.0f));
    }

    master_server_http_socket = nullptr;
    master_server_state = MasterServerState::Disabled;
}

void GameServer::startAudio(int32_t client_id, int32_t target_identifier)
{
    voice_targets[client_id] = onVoiceChat(client_id, target_identifier);

    sp::io::DataBuffer audio_packet;
    audio_packet << CMD_AUDIO_COMM_START << client_id;
    sendAudioPacketFrom(client_id, audio_packet);

    if (client_id != 0) audio_stream_manager.start(client_id);
}

void GameServer::gotAudioPacket(int32_t client_id, const unsigned char* packet, int packet_size)
{
    sp::io::DataBuffer audio_packet;
    audio_packet << CMD_AUDIO_COMM_DATA << client_id;
    audio_packet.appendRaw(packet, packet_size);
    sendAudioPacketFrom(client_id, audio_packet);

    if (client_id != 0)
        audio_stream_manager.receivedPacketFromNetwork(client_id, packet, packet_size);
}

void GameServer::stopAudio(int32_t client_id)
{
    sp::io::DataBuffer audio_packet;
    audio_packet << CMD_AUDIO_COMM_STOP << client_id;
    sendAudioPacketFrom(client_id, audio_packet);

    voice_targets.erase(client_id);

    if (client_id != 0) audio_stream_manager.stop(client_id);
}

void GameServer::sendAudioPacketFrom(int32_t client_id, sp::io::DataBuffer& packet)
{
    auto it = voice_targets.find(client_id);
    if (it == voice_targets.end()) return;

    auto& ids = it->second;
    for (auto& client : client_list)
    {
        if (client.receive_state != CRS_Auth && client.socket)
        {
            bool send = ids.find(client.client_id) != ids.end();

            if (client.proxy_ids.size() > 0)
            {
                sp::io::DataBuffer target_packet;
                target_packet << CMD_PROXY_TO_CLIENTS;
                for (auto id : client.proxy_ids)
                {
                    if (ids.find(id) != ids.end())
                    {
                        target_packet << id;
                        send = true;
                    }
                }
            }

            if (send) client.socket->queue(packet);
        }
    }
}

std::unordered_set<int32_t> GameServer::onVoiceChat(int32_t client_id, int32_t /*target_identifier*/)
{
    // Default, target all clients.
    std::unordered_set<int32_t> result;
    if (client_id != 0) result.insert(0);

    for (auto& client : client_list)
    {
        if (client.receive_state != CRS_Auth)
        {
            if (client_id != client.client_id)
                result.insert(client.client_id);

            for (auto id : client.proxy_ids)
                if (client_id != id) result.insert(id);
        }
    }
    return result;
}

static void parseRegistryUrl(const string& url, string& hostname, int& port, string& path_prefix)
{
    hostname = url;
    port = 80;
    path_prefix = "";

    if (hostname.startswith("http://"))
        hostname = hostname.substr(7);

    int path_start = hostname.find("/");
    if (path_start >= 0)
    {
        path_prefix = hostname.substr(path_start);
        hostname = hostname.substr(0, path_start);
    }

    int port_start = hostname.find(":");
    if (port_start >= 0)
    {
        port = hostname.substr(port_start + 1).toInt();
        hostname = hostname.substr(0, port_start);
    }
}

void GameServer::sendProxyRegistryDeregister()
{
    if (proxy_registry_url == "" || proxy_registry_assigned_port == 0)
        return;

    string hostname;
    int port;
    string path_prefix;
    parseRegistryUrl(proxy_registry_url, hostname, port, path_prefix);

    sp::io::http::Request http(hostname, port);
    http.setHeader("Content-Type", "application/x-www-form-urlencoded");
    string data = "password=" + proxy_registry_password
                + "&port=" + string(proxy_registry_assigned_port);

    const string full_path = path_prefix + "/deregister.php";
    auto response = http.post(full_path, data);
    if (response.status != 200)
        LOG(Warning, "[sp-gameserver] Deregistration at proxy registry ", full_path, " failed. (status ", response.status, ", body ", response.body, ").");

    proxy_registry_assigned_port = 0;
}

void GameServer::sendProxyRegistryHeartbeat()
{
    if (proxy_registry_url == "" || proxy_registry_assigned_port == 0)
        return;

    string hostname;
    int port;
    string path_prefix;
    parseRegistryUrl(proxy_registry_url, hostname, port, path_prefix);

    sp::io::http::Request http(hostname, port);
    http.setHeader("Content-Type", "application/x-www-form-urlencoded");
    string data = "password=" + proxy_registry_password
                + "&port=" + string(proxy_registry_assigned_port)
                + "&name=" + server_name
                + "&version=" + string(version_number);

    const string full_path = path_prefix + "/heartbeat.php";
    auto response = http.post(full_path, data);
    if (response.status != 200)
        LOG(Warning, "[sp-gameserver] Proxy registry heartbeat at ", full_path, " failed (status ", response.status, ", body ", response.body, ").");
}

void GameServer::registerOnProxyRegistry(string registry_url, string password)
{
    proxy_registry_url = registry_url;
    proxy_registry_password = password;

    string hostname;
    int port;
    string path_prefix;
    parseRegistryUrl(registry_url, hostname, port, path_prefix);

    LOG(Info, "[sp-gameserver] Registering with proxy registry at ", registry_url);

    sp::io::http::Request http(hostname, port);
    http.setHeader("Content-Type", "application/x-www-form-urlencoded");
    string data = "password=" + proxy_registry_password
                + "&name=" + server_name
                + "&version=" + string(version_number);

    const string full_path = path_prefix + "/register.php";
    auto response = http.post(full_path, data);
    if (response.status != 200)
    {
        LOG(Error, "[sp-gameserver] Registration to proxy registry at ", full_path, " failed (status ", response.status, ", body ", response.body, ").");
        return;
    }

    // Expected: "ASSIGNED <host> <port> <password>"
    auto parts = response.body.split(" ");
    if (parts.size() >= 3 && parts[0] == "ASSIGNED")
    {
        string proxy_host = parts[1];
        int proxy_port = parts[2].toInt();
        proxy_registry_assigned_port = proxy_port;
        proxy_registry_heartbeat_timer.repeat(60.0f);

        LOG(Info, "[sp-gameserver] Assigned proxy port ", proxy_port, ", connecting with retry...");

        // Retry connecting to the proxy, it might still be starting up.
        for (int attempt = 0; attempt < 10; attempt++)
        {
            connectToProxy(sp::io::network::Address(proxy_host), proxy_port);
            bool connected = false;

            for (auto& ci : client_list)
            {
                if (ci.socket && ci.receive_state == CRS_Auth)
                {
                    connected = true;
                    break;
                }
            }

            if (connected) break;
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }
    else if (response.body == "NO_PORTS_AVAILABLE")
        LOG(Error, "[sp-gameserver] Proxy registry reports no ports available.");
    else
        LOG(Error, "[sp-gameserver] Unexpected registry response: ", response.body);
}
