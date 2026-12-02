#include <io/http/websocket.h>
#include <stringutil/base64.h>
#include <stringutil/sha1.h>
#include <random.h>
#include <logging.h>
#ifdef SP_WEBSOCKET_EMSCRIPTEN
#include <emscripten/websocket.h>
#endif

namespace sp {
namespace io {
namespace http {
#ifndef SP_WEBSOCKET_EMSCRIPTEN
namespace websocket {
    static constexpr int fin_mask = 0x80;
    static constexpr int rsv_mask = 0x70;
    static constexpr int opcode_mask = 0x0f;

    static constexpr int mask_mask = 0x80;
    static constexpr int payload_length_mask = 0x7f;
    static constexpr int payload_length_16bit = 126;
    static constexpr int payload_length_64bit = 127;

    static constexpr int opcode_continuation = 0x00;
    static constexpr int opcode_text = 0x01;
    static constexpr int opcode_binary = 0x02;
    static constexpr int opcode_close = 0x08;
    static constexpr int opcode_ping = 0x09;
    static constexpr int opcode_pong = 0x0a;
};
#endif

Websocket::Websocket()
{
#ifndef SP_WEBSOCKET_EMSCRIPTEN
    socket = std::make_unique<network::TcpSocket>();
#endif
}

Websocket::Websocket(Websocket&& other)
{
    *this = std::move(other);
}

Websocket::~Websocket()
{
    close();
}

Websocket& Websocket::operator=(Websocket&& other)
{
    state = other.state;
    sub_protocol = std::move(other.sub_protocol);
    binary_frames = other.binary_frames;
#ifdef SP_WEBSOCKET_EMSCRIPTEN
    socket_handle = other.socket_handle;
    received_messages = std::move(other.received_messages);
    other.socket_handle = -1;
    other.state = State::Disconnected;
    other.received_messages.clear();
    //The callbacks receive the Websocket pointer as user data; re-register them
    //so they keep pointing at this object after the move.
    if (socket_handle > 0)
    {
        emscripten_websocket_set_onopen_callback(socket_handle, this, onOpen);
        emscripten_websocket_set_onerror_callback(socket_handle, this, onError);
        emscripten_websocket_set_onclose_callback(socket_handle, this, onClose);
        emscripten_websocket_set_onmessage_callback(socket_handle, this, onMessage);
    }
#else
    websock_key = std::move(other.websock_key);
    socket = std::move(other.socket);
    buffer = std::move(other.buffer);
    received_fragment = std::move(other.received_fragment);
    headers = std::move(other.headers);
    other.close();
#endif
    return *this;
}

void Websocket::setHeader(const string& key, const string& value)
{
#ifdef SP_WEBSOCKET_EMSCRIPTEN
    LOG(Error, "[sp-websocket] Tried to set a header on a websocket in web build, which is impossible.");
#else
    headers[key] = value;
#endif
}

void Websocket::setSubProtocol(const string& protocol)
{
    sub_protocol = protocol;
}

void Websocket::setBinary(bool enabled)
{
    binary_frames = enabled;
}

size_t Websocket::getBufferedAmount()
{
#ifdef SP_WEBSOCKET_EMSCRIPTEN
    size_t amount = 0;
    if (socket_handle > 0)
        emscripten_websocket_get_buffered_amount(socket_handle, &amount);
    return amount;
#else
    return 0;
#endif
}

bool Websocket::connect(const string& url)
{
    close();

    Scheme scheme = Scheme::Http;
    int scheme_length = 5;
    if (!url.startswith("ws://") && !url.startswith("wss://"))
        return false;
    if (url.startswith("wss://"))
    {
        scheme_length = 6;
        scheme = Scheme::Https;
    }
    int end_of_hostname = url.find("/", scheme_length);
    if (end_of_hostname == -1)
        end_of_hostname = static_cast<int>(url.size());
    //sp::string::substr takes [start, endpos), like Python slices.
    string hostname = url.substr(scheme_length, end_of_hostname);
    int port = scheme == Scheme::Https ? 443 : 80;
    if (hostname.find(":") != -1)
    {
        port = hostname.substr(hostname.find(":") + 1).toInt();
        hostname = hostname.substr(0, hostname.find(":"));
    }
    string path = end_of_hostname < static_cast<int>(url.size()) ? url.substr(end_of_hostname) : string("/");
    return connect(hostname, port, path, scheme);
}

bool Websocket::connect(const string& hostname, int port, const string& path, Scheme scheme)
{
    close();

    if (scheme == Scheme::Auto)
        scheme = port == 443 ? Scheme::Https : Scheme::Http;

#ifdef SP_WEBSOCKET_EMSCRIPTEN
    //The browser owns the socket. emscripten_websocket_new() connects
    //asynchronously; the open/error/close callbacks below drive the state.
    EmscriptenWebSocketCreateAttributes attributes;
    emscripten_websocket_init_create_attributes(&attributes);
    string url = (scheme == Scheme::Https ? "wss://" : "ws://") + hostname + ":" + string(port) + path;
    string protocol = sub_protocol.empty() ? string("chat") : sub_protocol;
    attributes.url = url.c_str();
    attributes.protocols = protocol.c_str();
    attributes.createOnMainThread = true;

    socket_handle = emscripten_websocket_new(&attributes);
    if (socket_handle <= 0)
    {
        //Negative results are EMSCRIPTEN_RESULT error codes, 0 means failure.
        LOG(Warning, "[sp-websocket] Failed to create browser websocket, result=", socket_handle);
        socket_handle = -1;
        state = State::Disconnected;
        return false;
    }

    emscripten_websocket_set_onopen_callback(socket_handle, this, onOpen);
    emscripten_websocket_set_onerror_callback(socket_handle, this, onError);
    emscripten_websocket_set_onclose_callback(socket_handle, this, onClose);
    emscripten_websocket_set_onmessage_callback(socket_handle, this, onMessage);
    state = State::Connecting;
#else
    if (scheme == Scheme::Https)
    {
#ifdef HAVE_OPENSSL
        if (!socket->connectSSL(io::network::Address(hostname), port))
            return false;
#else
        LOG(Warning, "[sp-websocket] WSS requested, but this build lacks SSL support.");
        return false;
#endif
    }
    else
    {
        if (!socket->connect(io::network::Address(hostname), port))
            return false;
    }

    for (int n = 0; n < 16; n++)
        websock_key += char(irandom(0, 255));

    websock_key = stringutil::base64::encode(websock_key);
    string request = "GET " + path + " HTTP/1.1\r\n"
        "Host: " + hostname + "\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "Sec-Websocket-Version: 13\r\n"
        "Sec-Websocket-Key: " + websock_key + "\r\n"
        "Sec-WebSocket-Protocol: " + (sub_protocol.empty() ? string("chat") : sub_protocol) + "\r\n"
        "Pragma: no-cache\r\n";

    for (auto& it : headers)
        request += it.first + ": " + it.second + "\r\n";
    request +=
        "Cache-Control: no-cache, no-store, must-revalidate\r\n"
        "\r\n";
    socket->send(request.data(), request.length());
    state = State::Connecting;
    socket->setBlocking(false);
#endif
    return true;
}

void Websocket::close()
{
#ifdef SP_WEBSOCKET_EMSCRIPTEN
    if (socket_handle > 0)
    {
        //close() is "eager read, lazy write": pending outbound data still
        //transfers. delete() releases the handle and its JS object.
        emscripten_websocket_close(socket_handle, 1000, "close");
        emscripten_websocket_delete(socket_handle);
        socket_handle = -1;
    }
    received_messages.clear();
#else
    if (socket)
        socket->close();
    buffer.clear();
    received_fragment.clear();
#endif
    state = State::Disconnected;
}

bool Websocket::isConnected()
{
    updateReceiveBuffer();
    return state == State::Operational;
}

bool Websocket::isConnecting()
{
    updateReceiveBuffer();
    return state == State::Connecting;
}

void Websocket::send(const io::DataBuffer& data_buffer)
{
    if (state != State::Operational) return;

#ifdef SP_WEBSOCKET_EMSCRIPTEN
    if (data_buffer.getDataSize() == 0) return;
    if (binary_frames)
    {
        emscripten_websocket_send_binary(socket_handle, const_cast<void*>(data_buffer.getData()), data_buffer.getDataSize());
    }
    else
    {
        //emscripten_websocket_send_utf8_text() sends a NUL terminated string.
        string text(static_cast<const char*>(data_buffer.getData()), data_buffer.getDataSize());
        emscripten_websocket_send_utf8_text(socket_handle, text.c_str());
    }
#else
    const int opcode = binary_frames ? websocket::opcode_binary : websocket::opcode_text;
    //Client-to-server frames must be masked (RFC 6455 5.3); servers close the
    //connection on unmasked frames.
    uint8_t mask_key[4] = {
        uint8_t(irandom(0, 255)),
        uint8_t(irandom(0, 255)),
        uint8_t(irandom(0, 255)),
        uint8_t(irandom(0, 255)),
    };
    if (data_buffer.getDataSize() < websocket::payload_length_16bit)
    {
        uint8_t header[] = {
            uint8_t(websocket::fin_mask | opcode),
            uint8_t(websocket::mask_mask | data_buffer.getDataSize()),
        };
        socket->send(header, sizeof(header));
    }
    else if (data_buffer.getDataSize() < (1 << 16))
    {
        uint8_t header[] = {
            uint8_t(websocket::fin_mask | opcode),
            uint8_t(websocket::mask_mask | websocket::payload_length_16bit),
            uint8_t((data_buffer.getDataSize() >> 8) & 0xFF),
            uint8_t(data_buffer.getDataSize() & 0xFF),
        };
        socket->send(header, sizeof(header));
    }
    else
    {
        uint8_t header[] = {
            uint8_t(websocket::fin_mask | opcode),
            uint8_t(websocket::mask_mask | websocket::payload_length_64bit),
            0, 0, 0, 0,
            uint8_t((data_buffer.getDataSize() >> 24) & 0xFF),
            uint8_t((data_buffer.getDataSize() >> 16) & 0xFF),
            uint8_t((data_buffer.getDataSize() >> 8) & 0xFF),
            uint8_t(data_buffer.getDataSize() & 0xFF),
        };
        socket->send(header, sizeof(header));
    }

    socket->send(mask_key, sizeof(mask_key));
    std::vector<uint8_t> masked_payload(data_buffer.getDataSize());
    const uint8_t* payload = static_cast<const uint8_t*>(data_buffer.getData());
    for (unsigned int n = 0; n < data_buffer.getDataSize(); n++)
        masked_payload[n] = payload[n] ^ mask_key[n % 4];
    socket->send(masked_payload.data(), masked_payload.size());
#endif
}

bool Websocket::receive(io::DataBuffer& data_buffer)
{
    updateReceiveBuffer();

    if (state == State::Operational)
    {
#ifdef SP_WEBSOCKET_EMSCRIPTEN
        if (received_messages.empty()) return false;
        data_buffer = std::move(received_messages.front());
        received_messages.erase(received_messages.begin());
        return true;
#else
        while (true)
        {
            if (buffer.size() < 2) return false;

            unsigned int payload_length = buffer[1] & websocket::payload_length_mask;
            int opcode = buffer[0] & websocket::opcode_mask;
            bool fin = buffer[0] & websocket::fin_mask;
            bool mask = buffer[1] & websocket::mask_mask;
            unsigned int index = 2;

            // Close the connection if any of the RSV bits are set.
            if (buffer[0] & websocket::rsv_mask)
            {
                LOG(Warning, "[sp-websocket] Closing client websocket due to RSV bits. Extensions are unsupported.");
                close();
                return false;
            }

            if (payload_length == websocket::payload_length_16bit)
            {
                if (buffer.size() < index + 2) return false;
                payload_length = uint8_t(buffer[index++]) << 8;
                payload_length |= uint8_t(buffer[index++]);
            }
            else if (payload_length == websocket::payload_length_64bit)
            {
                if (buffer.size() < index + 8) return false;
                index += 4;
                payload_length = uint8_t(buffer[index++]) << 24;
                payload_length |= uint8_t(buffer[index++]) << 16;
                payload_length |= uint8_t(buffer[index++]) << 8;
                payload_length |= uint8_t(buffer[index++]);
            }

            if (payload_length > max_message_size
                || uint64_t(received_fragment.size()) + payload_length > max_message_size)
            {
                LOG(Warning, "[sp-websocket] Closing client websocket, message exceeds the 1 MiB limit.");
                close();
                return false;
            }

            uint8_t mask_values[4] = {0, 0, 0, 0};
            if (mask)
            {
                if (buffer.size() < index + 4) return false;
                for (unsigned int n = 0; n < 4; n++)
                    mask_values[n] = buffer[index++];
                if (buffer.size() < index + payload_length) return false;
                for(unsigned int n = 0; n < payload_length; n++)
                    buffer[index + n] ^= mask_values[n % 4];
            }

            if (buffer.size() < index + payload_length) return false;

            std::vector<uint8_t> message(buffer.begin() + index, buffer.begin() + index + payload_length);
            buffer.erase(buffer.begin(), buffer.begin() + index + payload_length);

            switch (opcode)
            {
            case websocket::opcode_continuation:
                received_fragment.insert(received_fragment.end(), message.begin(), message.end());
                if (fin)
                {
                    data_buffer = std::move(received_fragment);
                    received_fragment.clear();
                    return true;
                }
                break;
            case websocket::opcode_text:
            case websocket::opcode_binary:
                if (fin)
                {
                    data_buffer = std::move(message);
                    return true;
                }
                else received_fragment = message;
                break;
            case websocket::opcode_close:
                {
                    uint8_t reply[] = {websocket::fin_mask | websocket::opcode_close, 0}; // Close packet
                    socket->send(reply, sizeof(reply));
                }
                close();
                return false;
            case websocket::opcode_ping:
                {
                    // Note: The standard says that we need to include the
                    // payload of the ping packet as payload in the pong packet.
                    // We ignore this, as this no client seems to use this.
                    uint8_t reply[] = {websocket::fin_mask | websocket::opcode_pong, 0};//pong packet
                    socket->send(reply, sizeof(reply));
                }
                break;
            case websocket::opcode_pong:
                // There's no need to track PONG replies. TCP/IP closes the
                // connection if the other side is gone.
                break;
            }
        }
#endif
    }
    return false;
}

void Websocket::send(const string& message)
{
    io::DataBuffer data_buffer;
    data_buffer.appendRaw(message.data(), message.size());
    send(data_buffer);
}

bool Websocket::receive(string& output)
{
    io::DataBuffer data_buffer;
    if (!receive(data_buffer)) return false;
    output = string(reinterpret_cast<const char*>(data_buffer.getData()), data_buffer.getDataSize());
    return true;
}

void Websocket::updateReceiveBuffer()
{
#ifdef SP_WEBSOCKET_EMSCRIPTEN
    //State transitions and inbound messages are delivered by the browser
    //callbacks; polling only performs deferred teardown so we never delete the
    //socket from inside its own callback.
    if (close_requested)
    {
        close_requested = false;
        close();
    }
#else
    char receive_buffer[4096];
    size_t received_size;
    received_size = socket->receive(receive_buffer, sizeof(receive_buffer));
    if (received_size > 0)
    {
        buffer.resize(buffer.size() + received_size);
        memcpy(&buffer[buffer.size()] - received_size, receive_buffer, received_size);
    }
    if (socket->getState() == sp::io::network::StreamSocket::State::Closed)
        state = State::Disconnected;

    if (state == State::Connecting)
    {
        string buffer_str = string(reinterpret_cast<const char*>(buffer.data()), static_cast<int>(buffer.size()));
        int headers_end = buffer_str.find("\r\n\r\n");
        if (headers_end > -1)
        {
            std::vector<string> header_data = buffer_str.substr(0, headers_end).split("\r\n");
            buffer.erase(buffer.begin(), buffer.begin() + headers_end + 4);
            std::vector<string> parts = header_data[0].split(" ", 2);
            if (parts.size() != 3)
            {
                LOG(Warning, "[sp-websocket] Connecting to websocket failed, incorrect reply on HTTP upgrade request.");
                close();
                return;
            }

            if (parts[1] != "101")
            {
                LOG(Warning, "[sp-websocket] Connecting to websocket failed, incorrect reply on HTTP upgrade request.");
                close();
                return;
            }

            std::unordered_map<string, string> headers;
            for (unsigned int n=1; n<header_data.size(); n++)
            {
                auto header_parts = header_data[n].partition(":");
                headers[header_parts.first.strip().lower()] = header_parts.second.strip();
            }

            if (headers.find("upgrade") == headers.end() || headers.find("connection") == headers.end() || headers.find("sec-websocket-accept") == headers.end())
            {
                LOG(Warning, "[sp-websocket] Connecting to websocket failed, incorrect reply on HTTP upgrade request");
                close();
                return;
            }

            if (headers["upgrade"].lower() != "websocket" || headers["connection"].lower() != "upgrade")
            {
                LOG(Warning, "[sp-websocket] Connecting to websocket failed, incorrect reply on HTTP upgrade request.");
                close();
                return;
            }

            if (headers["sec-websocket-accept"] != stringutil::SHA1(websock_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").base64())
            {
                LOG(Warning, "[sp-websocket] Connecting to websocket failed, incorrect reply on HTTP upgrade request.");
                close();
                return;
            }

            state = State::Operational;
        }
    }
#endif
}

#ifdef SP_WEBSOCKET_EMSCRIPTEN
bool Websocket::onOpen(int, const EmscriptenWebSocketOpenEvent*, void* user_data)
{
    auto* self = static_cast<Websocket*>(user_data);
    if (self)
        self->state = State::Operational;
    return true;
}

bool Websocket::onError(int, const EmscriptenWebSocketErrorEvent*, void* user_data)
{
    auto* self = static_cast<Websocket*>(user_data);
    if (self)
    {
        self->state = State::Disconnected;
        self->received_messages.clear();
    }
    return true;
}

bool Websocket::onClose(int, const EmscriptenWebSocketCloseEvent*, void* user_data)
{
    auto* self = static_cast<Websocket*>(user_data);
    if (self)
    {
        self->state = State::Disconnected;
        self->received_messages.clear();
    }
    return true;
}

bool Websocket::onMessage(int, const EmscriptenWebSocketMessageEvent* event, void* user_data)
{
    auto* self = static_cast<Websocket*>(user_data);
    if (!self || !event)
        return true;
    if (event->numBytes > max_message_size)
    {
        //Reject oversized messages, but defer teardown to updateReceiveBuffer().
        self->close_requested = true;
        return true;
    }
    self->received_messages.emplace_back(event->data, event->data + event->numBytes);
    return true;
}
#endif

}//namespace http
}//namespace io
}//namespace sp
