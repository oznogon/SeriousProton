#ifndef SP2_IO_HTTP_WEBSOCKET_SERVER_H
#define SP2_IO_HTTP_WEBSOCKET_SERVER_H

#include <io/network/streamSocket.h>
#include <nonCopyable.h>

#include <cstdint>
#include <memory>
#include <vector>


namespace sp {
namespace io {
namespace http {

//A single accepted WebSocket connection, exposed as a StreamSocket.
//
//Client frames are unmasked and reassembled; only binary messages are
//accepted. Text frames close the connection (see docs/web/contracts.md).
//Ping frames are answered with pong, close frames propagate, and fragmented
//messages are reassembled up to MaxMessageSize.
class WebsocketServerSocket : public network::StreamSocket
{
public:
    ~WebsocketServerSocket() override;

    void close() override;
    State getState() override;

    const string& getPath() const { return path; }
    const string& getOrigin() const { return origin; }

    static constexpr size_t MaxMessageSize = 1024 * 1024;
    static constexpr size_t SendBufferHighWater = 64 * 1024;

protected:
    size_t _send(const void* data, size_t size) override;
    size_t _receive(void* data, size_t size) override;

private:
    WebsocketServerSocket(intptr_t socket_handle, const string& origin, const string& path, const string& initial_data);
    friend class WebsocketListener;

    void readFromSocket();
    void parseFrames();
    void deliver(std::vector<uint8_t>& payload);
    void appendFrame(std::vector<uint8_t>& output, const void* data, size_t size, uint8_t opcode);
    void queueClose(uint16_t code);
    void flushOutgoing();
    void shutdownSocket();

    intptr_t socket_handle = -1;
    State state = State::Connected;
    string origin;
    string path;

    std::vector<uint8_t> input;       //Raw bytes received from the network.
    std::vector<uint8_t> fragment;    //Reassembly buffer for fragmented messages.
    bool fragment_started = false;
    std::vector<uint8_t> received;    //Decoded bytes waiting for _receive().
    size_t received_offset = 0;
    std::vector<uint8_t> outgoing;    //Framed bytes waiting to be written.
    size_t outgoing_offset = 0;
    bool close_sent = false;
};

//Native WebSocket server endpoint: a listening TCP socket that speaks the
//HTTP Upgrade handshake and hands out WebsocketServerSocket connections.
//
//The listener is poll based and never spawns threads. accept() processes
//pending handshakes and either returns a completed connection or nullptr.
class WebsocketListener : public sp::NonCopyable
{
public:
    WebsocketListener();
    ~WebsocketListener();

    //Listen on a TCP port. Pass 0 to pick an ephemeral port (see getPort()).
    bool listen(int port, const string& path = "/ee", const string& subprotocol = "ee-v1");
    void close();

    bool isListening() const;
    int getPort() const { return bound_port; }

    //Comma separated list of accepted Origin values. An empty list only allows
    //localhost origins (and clients that do not send an Origin header).
    void setOriginAllowlist(const string& comma_separated_origins);
    string getOriginAllowlist() const;

    //Poll for a completed handshake. Returns nullptr when no connection is
    //ready; call again on the next frame.
    std::unique_ptr<WebsocketServerSocket> accept();

private:
    struct PendingConnection
    {
        intptr_t socket_handle;
        string request;
    };

    std::unique_ptr<WebsocketServerSocket> processPending();

    intptr_t server_handle = -1;
    int bound_port = 0;
    string path;
    string subprotocol;
    std::vector<string> origin_allowlist;
    std::vector<PendingConnection> pending;
};

}//namespace http
}//namespace io
}//namespace sp

#endif//SP2_IO_HTTP_WEBSOCKET_SERVER_H
