#include <io/http/websocketServer.h>
#include <stringutil/base64.h>
#include <stringutil/sha1.h>
#include <logging.h>

#include <algorithm>
#include <cstring>
#include <unordered_map>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <unistd.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
#endif

namespace sp {
namespace io {
namespace http {

namespace websocket_server {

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

static constexpr size_t max_handshake_size = 16384;

#ifdef _WIN32
using socket_t = SOCKET;
static constexpr socket_t invalid_socket = INVALID_SOCKET;
static constexpr int send_flags = 0;

static bool lastErrorWouldBlock()
{
    return WSAGetLastError() == WSAEWOULDBLOCK;
}

static void closeSocket(socket_t socket)
{
    closesocket(socket);
}

static bool pollReadable(socket_t socket)
{
    WSAPOLLFD pfd;
    pfd.fd = socket;
    pfd.events = POLLRDNORM;
    pfd.revents = 0;
    return WSAPoll(&pfd, 1, 0) > 0;
}

static void initSocketLibrary()
{
    static bool initialized = false;
    if (!initialized)
    {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
        initialized = true;
    }
}
#else
using socket_t = int;
static constexpr socket_t invalid_socket = -1;
#if defined(__APPLE__)
static constexpr int send_flags = 0;
#else
static constexpr int send_flags = MSG_NOSIGNAL;
#endif

static bool lastErrorWouldBlock()
{
    return errno == EAGAIN || errno == EWOULDBLOCK;
}

static void closeSocket(socket_t socket)
{
    ::close(socket);
}

static bool pollReadable(socket_t socket)
{
    struct pollfd pfd;
    pfd.fd = socket;
    pfd.events = POLLIN;
    pfd.revents = 0;
    return ::poll(&pfd, 1, 0) > 0;
}

static void initSocketLibrary()
{
}
#endif

static bool setNonBlocking(socket_t socket)
{
#ifdef _WIN32
    u_long enabled = 1;
    return ioctlsocket(socket, FIONBIO, &enabled) == 0;
#else
    int flags = fcntl(socket, F_GETFL, 0);
    if (flags < 0)
        return false;
    return fcntl(socket, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

static bool sendAll(socket_t socket, const string& data)
{
    size_t done = 0;
    while (done < data.size())
    {
        auto result = ::send(socket, data.data() + done, static_cast<int>(data.size() - done), send_flags);
        if (result > 0)
        {
            done += static_cast<size_t>(result);
            continue;
        }
        if (result < 0 && lastErrorWouldBlock())
            continue;
        return false;
    }
    return true;
}

static bool peerClosed(socket_t socket)
{
    char byte;
    auto result = ::recv(socket, &byte, 1, MSG_PEEK);
    if (result == 0)
        return true;
    if (result < 0)
        return !lastErrorWouldBlock();
    return false;
}

//Split a comma separated header value and compare tokens case insensitively.
static bool headerHasToken(const string& value, const string& token)
{
    for (const auto& part : value.split(","))
    {
        if (part.strip().lower() == token.lower())
            return true;
    }
    return false;
}

static bool isLocalOrigin(const string& origin)
{
    string rest = origin;
    int scheme = rest.find("://");
    if (scheme != -1)
        rest = rest.substr(scheme + 3);
    int slash = rest.find("/");
    if (slash != -1)
        rest = rest.substr(0, slash);

    string host = rest;
    if (host.startswith("["))
    {
        int close = host.find("]");
        if (close != -1)
            host = host.substr(0, close + 1);
    }
    else if (host.find(":") != -1)
    {
        host = host.substr(0, host.find(":"));
    }
    return host == "localhost" || host == "127.0.0.1" || host == "::1" || host == "[::1]";
}

static bool originAllowed(const string& origin, const std::vector<string>& allowlist)
{
    //Non-browser clients (including WebsocketStreamSocket) do not send Origin.
    if (origin.strip().empty())
        return true;
    if (allowlist.empty())
        return isLocalOrigin(origin);
    for (const auto& entry : allowlist)
    {
        if (entry == origin.strip().lower())
            return true;
    }
    return false;
}

static void rejectHandshake(socket_t socket, const string& status, const string& reason, const string& extra_headers = "")
{
    string response = "HTTP/1.1 " + status + " " + reason + "\r\n"
        "Connection: close\r\n"
        "Content-Length: 0\r\n" + extra_headers + "\r\n";
    sendAll(socket, response);
}

static bool finishHandshake(socket_t socket, const string& request, const string& expected_path,
                            const string& expected_protocol, const std::vector<string>& allowlist,
                            string& origin_out, string& leftover_out)
{
    int headers_end = request.find("\r\n\r\n");
    if (headers_end == -1)
    {
        rejectHandshake(socket, "400", "Bad Request");
        return false;
    }
    leftover_out = request.substr(headers_end + 4);

    auto lines = request.substr(0, headers_end).split("\r\n");
    if (lines.empty())
    {
        rejectHandshake(socket, "400", "Bad Request");
        return false;
    }
    auto request_parts = lines[0].split(" ", 2);
    if (request_parts.size() < 3 || request_parts[0] != "GET")
    {
        rejectHandshake(socket, "405", "Method Not Allowed", "Allow: GET\r\n");
        return false;
    }

    string target = request_parts[1];
    int query = target.find("?");
    if (query != -1)
        target = target.substr(0, query);
    if (!expected_path.empty() && target != expected_path)
    {
        rejectHandshake(socket, "404", "Not Found");
        return false;
    }

    std::unordered_map<string, string> headers;
    for (unsigned int n = 1; n < lines.size(); n++)
    {
        auto parts = lines[n].partition(":");
        string key = parts.first.strip().lower();
        if (key.empty())
            continue;
        auto existing = headers.find(key);
        if (existing == headers.end())
            headers[key] = parts.second.strip();
        else
            existing->second += ", " + parts.second.strip();
    }

    auto upgrade = headers.find("upgrade");
    auto connection = headers.find("connection");
    if (upgrade == headers.end() || upgrade->second.lower() != "websocket"
        || connection == headers.end() || !headerHasToken(connection->second, "upgrade"))
    {
        rejectHandshake(socket, "400", "Bad Request");
        return false;
    }

    auto version = headers.find("sec-websocket-version");
    if (version == headers.end() || version->second.strip() != "13")
    {
        rejectHandshake(socket, "426", "Upgrade Required", "Sec-WebSocket-Version: 13\r\n");
        return false;
    }

    auto key = headers.find("sec-websocket-key");
    if (key == headers.end() || stringutil::base64::decode(key->second.strip()).size() != 16)
    {
        LOG(Warning, "[sp-websocket-server] Rejecting handshake with invalid Sec-WebSocket-Key.");
        rejectHandshake(socket, "400", "Bad Request");
        return false;
    }

    auto protocol = headers.find("sec-websocket-protocol");
    if (!expected_protocol.empty()
        && (protocol == headers.end() || !headerHasToken(protocol->second, expected_protocol)))
    {
        LOG(Warning, "[sp-websocket-server] Rejecting handshake without the ", expected_protocol, " subprotocol.");
        rejectHandshake(socket, "400", "Bad Request");
        return false;
    }

    auto origin = headers.find("origin");
    string origin_value = origin == headers.end() ? string() : origin->second.strip();
    if (!originAllowed(origin_value, allowlist))
    {
        LOG(Warning, "[sp-websocket-server] Rejecting handshake from origin: ", origin_value);
        rejectHandshake(socket, "403", "Forbidden");
        return false;
    }

    string accept = stringutil::SHA1(key->second.strip() + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").base64();
    string response = "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " + accept + "\r\n";
    if (!expected_protocol.empty())
        response += "Sec-WebSocket-Protocol: " + expected_protocol + "\r\n";
    response += "\r\n";

    if (!sendAll(socket, response))
    {
        LOG(Warning, "[sp-websocket-server] Failed to send the HTTP upgrade response.");
        return false;
    }

    origin_out = origin_value;
    return true;
}

}//namespace websocket_server

WebsocketServerSocket::WebsocketServerSocket(intptr_t handle, const string& initial_origin, const string& initial_path, const string& initial_data)
: socket_handle(handle), origin(initial_origin), path(initial_path)
{
    input.insert(input.end(), initial_data.begin(), initial_data.end());
}

WebsocketServerSocket::~WebsocketServerSocket()
{
    close();
}

void WebsocketServerSocket::close()
{
    if (socket_handle != -1)
    {
        if (state == State::Connected && !close_sent)
            queueClose(1000);
        flushOutgoing();
        shutdownSocket();
    }
    state = State::Closed;
    input.clear();
    fragment.clear();
    fragment_started = false;
    received.clear();
    received_offset = 0;
    outgoing.clear();
    outgoing_offset = 0;
    clearQueue();
}

network::StreamSocket::State WebsocketServerSocket::getState()
{
    if (state == State::Connected)
    {
        flushOutgoing();
        if (socket_handle != -1 && input.empty() && websocket_server::peerClosed(websocket_server::socket_t(socket_handle)))
            close();
    }
    return state;
}

size_t WebsocketServerSocket::_send(const void* data, size_t size)
{
    if (state != State::Connected || size == 0)
        return 0;

    flushOutgoing();

    const char* bytes = static_cast<const char*>(data);
    size_t done = 0;
    while (done < size)
    {
        if (outgoing.size() - outgoing_offset > SendBufferHighWater)
            break;
        size_t chunk = std::min<size_t>(64 * 1024, size - done);
        appendFrame(outgoing, bytes + done, chunk, websocket_server::opcode_binary);
        flushOutgoing();
        done += chunk;
    }
    return done;
}

size_t WebsocketServerSocket::_receive(void* data, size_t size)
{
    if (state != State::Connected)
        return 0;

    flushOutgoing();
    readFromSocket();
    if (state == State::Connected)
        parseFrames();
    if (state != State::Connected)
        return 0;

    size_t available = received.size() - received_offset;
    if (available == 0)
        return 0;

    size_t count = std::min(available, size);
    memcpy(data, received.data() + received_offset, count);
    received_offset += count;

    if (received_offset == received.size())
    {
        received.clear();
        received_offset = 0;
    }
    else if (received_offset > SendBufferHighWater && received_offset * 2 > received.size())
    {
        received.erase(received.begin(), received.begin() + received_offset);
        received_offset = 0;
    }

    return count;
}

void WebsocketServerSocket::readFromSocket()
{
    if (socket_handle == -1)
        return;

    char buffer[16384];
    while (true)
    {
        auto result = ::recv(websocket_server::socket_t(socket_handle), buffer, sizeof(buffer), 0);
        if (result > 0)
        {
            input.insert(input.end(), buffer, buffer + result);
            if (input.size() > MaxMessageSize + 65536)
            {
                queueClose(1009);
                shutdownSocket();
                return;
            }
        }
        else if (result == 0)
        {
            shutdownSocket();
            return;
        }
        else
        {
            if (websocket_server::lastErrorWouldBlock())
                break;
            shutdownSocket();
            return;
        }
    }
}

void WebsocketServerSocket::parseFrames()
{
    size_t offset = 0;
    while (input.size() - offset >= 2)
    {
        uint8_t first = input[offset];
        uint8_t second = input[offset + 1];
        bool fin = (first & websocket_server::fin_mask) != 0;
        int opcode = first & websocket_server::opcode_mask;
        bool masked = (second & websocket_server::mask_mask) != 0;
        uint64_t payload_length = second & websocket_server::payload_length_mask;
        size_t header_size = 2;

        if (first & websocket_server::rsv_mask)
        {
            LOG(Warning, "[sp-websocket-server] Closing connection due to unsupported RSV bits.");
            queueClose(1002);
            shutdownSocket();
            return;
        }

        if (payload_length == websocket_server::payload_length_16bit)
        {
            if (input.size() - offset < 4)
                break;
            payload_length = (uint64_t(input[offset + 2]) << 8) | input[offset + 3];
            header_size = 4;
        }
        else if (payload_length == websocket_server::payload_length_64bit)
        {
            if (input.size() - offset < 10)
                break;
            payload_length = 0;
            for (int n = 0; n < 8; n++)
                payload_length = (payload_length << 8) | input[offset + 2 + n];
            header_size = 10;
        }

        if (payload_length > MaxMessageSize)
        {
            LOG(Warning, "[sp-websocket-server] Closing connection due to oversized frame.");
            queueClose(1009);
            shutdownSocket();
            return;
        }

        if (!masked)
        {
            LOG(Warning, "[sp-websocket-server] Closing connection because a client frame was not masked.");
            queueClose(1002);
            shutdownSocket();
            return;
        }

        if (input.size() - offset < header_size + 4)
            break;
        uint8_t mask[4] = {
            input[offset + header_size + 0],
            input[offset + header_size + 1],
            input[offset + header_size + 2],
            input[offset + header_size + 3],
        };
        size_t payload_offset = offset + header_size + 4;
        if (input.size() - payload_offset < payload_length)
            break;

        std::vector<uint8_t> payload(static_cast<size_t>(payload_length));
        for (size_t n = 0; n < payload.size(); n++)
            payload[n] = input[payload_offset + n] ^ mask[n % 4];

        offset = payload_offset + static_cast<size_t>(payload_length);

        switch (opcode)
        {
        case websocket_server::opcode_continuation:
            if (!fragment_started)
            {
                LOG(Warning, "[sp-websocket-server] Closing connection due to an unexpected continuation frame.");
                queueClose(1002);
                shutdownSocket();
                return;
            }
            fragment.insert(fragment.end(), payload.begin(), payload.end());
            if (fragment.size() > MaxMessageSize)
            {
                queueClose(1009);
                shutdownSocket();
                return;
            }
            if (fin)
            {
                deliver(fragment);
                fragment.clear();
                fragment_started = false;
                if (state != State::Connected)
                    return;
            }
            break;
        case websocket_server::opcode_text:
            LOG(Warning, "[sp-websocket-server] Closing connection because text frames are unsupported.");
            queueClose(1003);
            shutdownSocket();
            return;
        case websocket_server::opcode_binary:
            if (fragment_started)
            {
                LOG(Warning, "[sp-websocket-server] Closing connection due to a new message inside a fragmented message.");
                queueClose(1002);
                shutdownSocket();
                return;
            }
            if (fin)
            {
                deliver(payload);
                if (state != State::Connected)
                    return;
            }
            else
            {
                fragment = std::move(payload);
                fragment_started = true;
            }
            break;
        case websocket_server::opcode_close:
            queueClose(payload.size() >= 2 ? uint16_t((payload[0] << 8) | payload[1]) : 1000);
            shutdownSocket();
            return;
        case websocket_server::opcode_ping:
            appendFrame(outgoing, payload.data(), payload.size(), websocket_server::opcode_pong);
            flushOutgoing();
            break;
        case websocket_server::opcode_pong:
            break;
        default:
            LOG(Warning, "[sp-websocket-server] Closing connection due to an unknown opcode.");
            queueClose(1002);
            shutdownSocket();
            return;
        }
    }

    if (offset > 0)
        input.erase(input.begin(), input.begin() + offset);
}

void WebsocketServerSocket::deliver(std::vector<uint8_t>& payload)
{
    if (received_offset == received.size())
    {
        received.clear();
        received_offset = 0;
    }
    if (received.size() - received_offset + payload.size() > MaxMessageSize * 4)
    {
        LOG(Warning, "[sp-websocket-server] Closing connection because the receive queue is full.");
        queueClose(1009);
        shutdownSocket();
        return;
    }
    received.insert(received.end(), payload.begin(), payload.end());
}

void WebsocketServerSocket::appendFrame(std::vector<uint8_t>& output, const void* data, size_t size, uint8_t opcode)
{
    uint8_t header[10];
    size_t header_size = 0;
    header[0] = uint8_t(websocket_server::fin_mask | opcode);
    if (size < websocket_server::payload_length_16bit)
    {
        header[1] = uint8_t(size);
        header_size = 2;
    }
    else if (size < 65536)
    {
        header[1] = websocket_server::payload_length_16bit;
        header[2] = uint8_t((size >> 8) & 0xff);
        header[3] = uint8_t(size & 0xff);
        header_size = 4;
    }
    else
    {
        header[1] = websocket_server::payload_length_64bit;
        for (int n = 0; n < 8; n++)
            header[2 + n] = uint8_t((uint64_t(size) >> (8 * (7 - n))) & 0xff);
        header_size = 10;
    }
    output.insert(output.end(), header, header + header_size);
    const auto* bytes = static_cast<const uint8_t*>(data);
    output.insert(output.end(), bytes, bytes + size);
}

void WebsocketServerSocket::queueClose(uint16_t code)
{
    if (close_sent)
        return;
    uint8_t payload[2] = {uint8_t((code >> 8) & 0xff), uint8_t(code & 0xff)};
    appendFrame(outgoing, payload, sizeof(payload), websocket_server::opcode_close);
    close_sent = true;
    flushOutgoing();
}

void WebsocketServerSocket::flushOutgoing()
{
    if (socket_handle == -1)
        return;

    while (outgoing_offset < outgoing.size())
    {
        auto result = ::send(websocket_server::socket_t(socket_handle),
                             outgoing.data() + outgoing_offset,
                             static_cast<int>(std::min<size_t>(65536, outgoing.size() - outgoing_offset)),
                             websocket_server::send_flags);
        if (result > 0)
        {
            outgoing_offset += static_cast<size_t>(result);
            continue;
        }
        if (result < 0 && websocket_server::lastErrorWouldBlock())
            return;
        shutdownSocket();
        return;
    }

    outgoing.clear();
    outgoing_offset = 0;
}

void WebsocketServerSocket::shutdownSocket()
{
    if (socket_handle != -1)
    {
        websocket_server::closeSocket(websocket_server::socket_t(socket_handle));
        socket_handle = -1;
    }
    state = State::Closed;
}

WebsocketListener::WebsocketListener()
{
}

WebsocketListener::~WebsocketListener()
{
    close();
}

bool WebsocketListener::listen(int port, const string& listen_path, const string& listen_subprotocol)
{
    close();
    websocket_server::initSocketLibrary();

    websocket_server::socket_t handle = ::socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    if (handle != websocket_server::invalid_socket)
    {
        int enabled = 1;
        ::setsockopt(handle, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&enabled), sizeof(enabled));
        int disabled = 0;
        ::setsockopt(handle, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&disabled), sizeof(disabled));

        struct sockaddr_in6 address;
        memset(&address, 0, sizeof(address));
        address.sin6_family = AF_INET6;
        address.sin6_addr = in6addr_any;
        address.sin6_port = htons(uint16_t(port));
        if (::bind(handle, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) < 0)
        {
            websocket_server::closeSocket(handle);
            handle = websocket_server::invalid_socket;
        }
    }
    if (handle == websocket_server::invalid_socket)
    {
        handle = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (handle == websocket_server::invalid_socket)
            return false;

        int enabled = 1;
        ::setsockopt(handle, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&enabled), sizeof(enabled));

        struct sockaddr_in address;
        memset(&address, 0, sizeof(address));
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_ANY);
        address.sin_port = htons(uint16_t(port));
        if (::bind(handle, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) < 0)
        {
            websocket_server::closeSocket(handle);
            return false;
        }
    }

    if (::listen(handle, 16) < 0 || !websocket_server::setNonBlocking(handle))
    {
        websocket_server::closeSocket(handle);
        return false;
    }

    struct sockaddr_storage address;
#ifdef _WIN32
    int address_length = sizeof(address);
#else
    socklen_t address_length = sizeof(address);
#endif
    if (::getsockname(handle, reinterpret_cast<struct sockaddr*>(&address), &address_length) == 0)
    {
        if (address.ss_family == AF_INET6)
            bound_port = ntohs(reinterpret_cast<struct sockaddr_in6*>(&address)->sin6_port);
        else if (address.ss_family == AF_INET)
            bound_port = ntohs(reinterpret_cast<struct sockaddr_in*>(&address)->sin_port);
    }

    server_handle = intptr_t(handle);
    path = listen_path;
    subprotocol = listen_subprotocol;
    return true;
}

void WebsocketListener::close()
{
    for (auto& connection : pending)
        websocket_server::closeSocket(websocket_server::socket_t(connection.socket_handle));
    pending.clear();
    if (server_handle != -1)
    {
        websocket_server::closeSocket(websocket_server::socket_t(server_handle));
        server_handle = -1;
    }
    bound_port = 0;
}

bool WebsocketListener::isListening() const
{
    return server_handle != -1;
}

void WebsocketListener::setOriginAllowlist(const string& comma_separated_origins)
{
    origin_allowlist.clear();
    for (const auto& entry : comma_separated_origins.split(","))
    {
        string origin = entry.strip().lower();
        if (!origin.empty())
            origin_allowlist.push_back(origin);
    }
}

string WebsocketListener::getOriginAllowlist() const
{
    string result;
    for (const auto& entry : origin_allowlist)
    {
        if (!result.empty())
            result += ",";
        result += entry;
    }
    return result;
}

std::unique_ptr<WebsocketServerSocket> WebsocketListener::accept()
{
    if (server_handle == -1)
        return nullptr;

    if (auto socket = processPending())
        return socket;

    while (true)
    {
        auto handle = ::accept(websocket_server::socket_t(server_handle), nullptr, nullptr);
        if (handle == websocket_server::invalid_socket)
            break;
        //Handshake reads/writes use the blocking mode; the completed socket is
        //switched to non-blocking in processPending().
        pending.push_back({intptr_t(handle), string()});
    }

    return processPending();
}

std::unique_ptr<WebsocketServerSocket> WebsocketListener::processPending()
{
    for (size_t index = 0; index < pending.size();)
    {
        auto& connection = pending[index];
        auto handle = websocket_server::socket_t(connection.socket_handle);
        bool complete = false;
        bool closed = false;

        while (!complete && !closed)
        {
            if (!websocket_server::pollReadable(handle))
                break;

            char buffer[4096];
            auto result = ::recv(handle, buffer, sizeof(buffer), 0);
            if (result > 0)
            {
                connection.request.append(buffer, static_cast<size_t>(result));
                if (connection.request.find("\r\n\r\n") != -1)
                    complete = true;
                else if (connection.request.size() > websocket_server::max_handshake_size)
                {
                    websocket_server::rejectHandshake(handle, "431", "Request Header Fields Too Large");
                    closed = true;
                }
            }
            else if (result == 0)
            {
                closed = true;
            }
            else if (!websocket_server::lastErrorWouldBlock())
            {
                closed = true;
            }
            else
            {
                break;
            }
        }

        if (complete)
        {
            string request = connection.request;
            intptr_t socket_handle = connection.socket_handle;
            pending.erase(pending.begin() + index);

            string origin;
            string leftover;
            if (websocket_server::finishHandshake(handle, request, path, subprotocol, origin_allowlist, origin, leftover))
            {
                websocket_server::setNonBlocking(handle);
                return std::unique_ptr<WebsocketServerSocket>(
                    new WebsocketServerSocket(socket_handle, origin, path, leftover));
            }
            websocket_server::closeSocket(handle);
            continue;
        }

        if (closed)
        {
            websocket_server::closeSocket(handle);
            pending.erase(pending.begin() + index);
            continue;
        }
        index++;
    }
    return nullptr;
}

}//namespace http
}//namespace io
}//namespace sp
