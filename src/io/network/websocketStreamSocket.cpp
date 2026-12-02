#include <io/network/websocketStreamSocket.h>
#include <logging.h>

#include <algorithm>
#include <cstring>

namespace sp {
namespace io {
namespace network {

namespace {
//Keep the subprotocol in one place; shared with the native server endpoint.
constexpr const char* websocket_subprotocol = "ee-v1";
}

WebsocketStreamSocket::WebsocketStreamSocket()
{
}

WebsocketStreamSocket::WebsocketStreamSocket(const string& url)
{
    connect(url);
}

WebsocketStreamSocket::WebsocketStreamSocket(const string& host, int port, const string& path, bool secure)
{
    connect(host, port, path, secure);
}

WebsocketStreamSocket::~WebsocketStreamSocket()
{
    close();
}

bool WebsocketStreamSocket::connect(const string& url)
{
    close();
    websocket.setSubProtocol(websocket_subprotocol);
    websocket.setBinary(true);
    if (!websocket.connect(url))
    {
        state = State::Closed;
        return false;
    }
    state = State::Connecting;
    return true;
}

bool WebsocketStreamSocket::connect(const string& host, int port, const string& path, bool secure)
{
    close();
    websocket.setSubProtocol(websocket_subprotocol);
    websocket.setBinary(true);
    auto scheme = secure ? http::Websocket::Scheme::Https : http::Websocket::Scheme::Http;
    if (!websocket.connect(host, port, path, scheme))
    {
        state = State::Closed;
        return false;
    }
    state = State::Connecting;
    return true;
}

void WebsocketStreamSocket::close()
{
    websocket.close();
    receive_queue.clear();
    receive_offset = 0;
    state = State::Closed;
    clearQueue();
}

StreamSocket::State WebsocketStreamSocket::getState()
{
    if (state == State::Connecting)
    {
        if (websocket.isConnected())
            state = State::Connected;
        else if (!websocket.isConnecting())
            state = State::Closed;
    }

    if (state == State::Connected)
    {
        if (!websocket.isConnected())
            state = State::Closed;
        else
            pumpReceive();
    }

    return state;
}

void WebsocketStreamSocket::fail()
{
    LOG(Warning, "[sp-websocket-stream] Closing websocket stream because of an oversized or invalid message.");
    close();
}

void WebsocketStreamSocket::pumpReceive()
{
    while (state == State::Connected)
    {
        io::DataBuffer message;
        if (!websocket.receive(message))
            break;

        if (message.getDataSize() > MaxMessageSize)
        {
            fail();
            return;
        }

        const auto* data = static_cast<const uint8_t*>(message.getData());
        receive_queue.insert(receive_queue.end(), data, data + message.getDataSize());
    }
}

size_t WebsocketStreamSocket::_send(const void* data, size_t size)
{
    if (state != State::Connected || size == 0)
        return 0;

    const char* bytes = static_cast<const char*>(data);
    size_t done = 0;
    while (done < size)
    {
        //Backpressure: the base class keeps the remainder queued and retries
        //from the next _receive()/sendSendQueue() call.
        if (websocket.getBufferedAmount() > SendBufferHighWater)
            break;

        size_t chunk = std::min(SendChunkSize, size - done);
        io::DataBuffer message;
        message.appendRaw(bytes + done, chunk);
        websocket.send(message);
        done += chunk;
    }
    return done;
}

size_t WebsocketStreamSocket::_receive(void* data, size_t size)
{
    if (state != State::Connected)
        return 0;

    //Retry bytes that were queued while the websocket was under backpressure.
    sendSendQueue();

    size_t available = receive_queue.size() - receive_offset;
    if (available == 0)
    {
        pumpReceive();
        available = receive_queue.size() - receive_offset;
        if (available == 0)
            return 0;
    }

    size_t count = std::min(available, size);
    memcpy(data, receive_queue.data() + receive_offset, count);
    receive_offset += count;

    if (receive_offset == receive_queue.size())
    {
        receive_queue.clear();
        receive_offset = 0;
    }
    else if (receive_offset > SendBufferHighWater && receive_offset * 2 > receive_queue.size())
    {
        receive_queue.erase(receive_queue.begin(), receive_queue.begin() + receive_offset);
        receive_offset = 0;
    }

    return count;
}

}//namespace network
}//namespace io
}//namespace sp
