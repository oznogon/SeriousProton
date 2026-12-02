#ifndef SP2_IO_NETWORK_WEBSOCKET_STREAM_SOCKET_H
#define SP2_IO_NETWORK_WEBSOCKET_STREAM_SOCKET_H

#include <io/network/streamSocket.h>
#include <io/http/websocket.h>

#include <vector>


namespace sp {
namespace io {
namespace network {

//StreamSocket transport over a WebSocket connection.
//
//The WebSocket protocol is message based, while StreamSocket is a byte stream.
//Inbound messages are appended to a receive queue and handed out byte by byte,
//so message boundaries are invisible to callers. Outbound data is split into
//binary messages of at most SendChunkSize bytes.
//
//The socket speaks the "ee-v1" subprotocol and always sends binary frames, as
//required by docs/web/contracts.md. Connecting is asynchronous: getState()
//returns Connecting until the WebSocket open event is observed.
class WebsocketStreamSocket : public StreamSocket
{
public:
    WebsocketStreamSocket();
    explicit WebsocketStreamSocket(const string& url);
    WebsocketStreamSocket(const string& host, int port, const string& path, bool secure = false);
    ~WebsocketStreamSocket() override;

    //Parse ws://host:port/path or wss://host:port/path and start connecting.
    bool connect(const string& url);
    bool connect(const string& host, int port, const string& path, bool secure = false);

    void close() override;
    State getState() override;

    //Largest message accepted from the peer (contract: 1 MiB). Larger messages
    //close the connection.
    static constexpr size_t MaxMessageSize = 1024 * 1024;
    //Pause sending when this many bytes are buffered in the browser websocket.
    static constexpr size_t SendBufferHighWater = 64 * 1024;
    //Size of a single outbound websocket message.
    static constexpr size_t SendChunkSize = 16 * 1024;

protected:
    size_t _send(const void* data, size_t size) override;
    size_t _receive(void* data, size_t size) override;

private:
    void pumpReceive();
    void fail();

    http::Websocket websocket;
    std::vector<uint8_t> receive_queue;
    size_t receive_offset = 0;
    State state = State::Closed;
};


}//namespace network
}//namespace io
}//namespace sp

#endif//SP2_IO_NETWORK_WEBSOCKET_STREAM_SOCKET_H
