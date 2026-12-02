#ifndef SP2_IO_HTTP_WEBSOCKET_H
#define SP2_IO_HTTP_WEBSOCKET_H

#include <nonCopyable.h>
#include <io/network/tcpSocket.h>
#include <unordered_map>
#include <vector>

//EMSCRIPTEN is the define used elsewhere in SeriousProton, but emscripten's
//compiler only predefines __EMSCRIPTEN__. Accept both so the browser backend
//is selected in a plain emcc build too.
#if defined(EMSCRIPTEN) || defined(__EMSCRIPTEN__)
#define SP_WEBSOCKET_EMSCRIPTEN 1
#endif

#ifdef SP_WEBSOCKET_EMSCRIPTEN
#include <emscripten/websocket.h>
#else
#include <memory>
#endif

namespace sp {
namespace io {
namespace http {

class Websocket : public sp::NonCopyable
{
public:
    enum class Scheme
    {
        Auto,
        Http,
        Https
    };

    Websocket();
    Websocket(Websocket&& other);
    ~Websocket();

    Websocket& operator=(Websocket&& other);

    ///Connect to a http server with the websocket protocol. The URL should be composed like:
    /// ws://server.com/path
    ///     Returns true when the initial connection is done. But actual protocol negotiation is still happening.
    ///     isConnected will become true when negotiation is done.
    bool connect(const string& url);
    bool connect(const string& hostname, int port, const string& path, Scheme scheme=Scheme::Auto);
    void close();

    void setHeader(const string& key, const string& value);

    ///Subprotocol advertised in the Sec-WebSocket-Protocol handshake header.
    ///An empty value keeps the historical "chat" subprotocol used by the
    ///native engine, so existing callers are unaffected.
    void setSubProtocol(const string& protocol);
    ///Send binary frames instead of text frames. Defaults to false to preserve
    ///the historical native behaviour. WebsocketStreamSocket enables this.
    void setBinary(bool enabled);

    ///Number of bytes still queued in the underlying transport. Native builds
    ///return 0 because TcpSocket queues internally and never drops data.
    size_t getBufferedAmount();

    bool isConnected();
    bool isConnecting();

    void send(const string& message);
    bool receive(string& message);

    void send(const io::DataBuffer& data_buffer);
    bool receive(io::DataBuffer& data_buffer);
private:
    void updateReceiveBuffer();

    //Maximum message size accepted from the peer. Larger messages close the
    //socket instead of being buffered (see docs/web/contracts.md).
    static constexpr size_t max_message_size = 1024 * 1024;

    enum class State
    {
        Disconnected,
        Connecting,
        Operational,
    } state = State::Disconnected;

#ifdef SP_WEBSOCKET_EMSCRIPTEN
    static bool onOpen(int event_type, const EmscriptenWebSocketOpenEvent* event, void* user_data);
    static bool onError(int event_type, const EmscriptenWebSocketErrorEvent* event, void* user_data);
    static bool onClose(int event_type, const EmscriptenWebSocketCloseEvent* event, void* user_data);
    static bool onMessage(int event_type, const EmscriptenWebSocketMessageEvent* event, void* user_data);

    int socket_handle = -1;
    std::vector<std::vector<uint8_t>> received_messages;
    //Set from a JS callback when the socket must be torn down. Deleting the
    //emscripten websocket from inside its own callback is avoided; close()
    //runs on the next poll instead.
    bool close_requested = false;
#else
    string websock_key;
    std::unique_ptr<sp::io::network::TcpSocket> socket;
    std::vector<uint8_t> buffer;
    std::vector<uint8_t> received_fragment;
    std::unordered_map<string, string> headers;
#endif
    string sub_protocol;
    bool binary_frames = false;
};

}//namespace http
}//namespace io
}//namespace sp

#endif//SP2_IO_HTTP_WEBSOCKET_H
