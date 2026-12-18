#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef SECURITY_WIN32
#define SECURITY_WIN32
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <Windows.h>
#include <security.h>
#include <schannel.h>

#include "net/rtmp_publisher.hpp"
#include "common/hr_util.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <random>
#include <sstream>
#include <unordered_map>

namespace dualamd {

namespace {

constexpr uint32_t kDefaultOutChunkSize = 4096;
constexpr uint32_t kWindowAckSize = 2'500'000;
constexpr size_t kSoftVideoQueueLimit = 180; // ~3.0 s @ 60 fps
constexpr size_t kHardVideoQueueLimit = 300; // ~5.0 s @ 60 fps
constexpr size_t kHardAudioQueueLimit = 250; // ~5.3 s @ 48 kHz AAC

// ---- Big-endian / Little-endian serialization helpers ----

void AppendBE16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void AppendBE24(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void AppendBE32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void AppendLE32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

uint16_t ReadBE16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t ReadBE24(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 16) |
           (static_cast<uint32_t>(p[1]) << 8) |
           static_cast<uint32_t>(p[2]);
}

uint32_t ReadBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint32_t ReadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

// ---- AMF0 Encoder ----

void WriteAmf0Number(std::vector<uint8_t>& out, double v) {
    out.push_back(0x00);
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<uint8_t>((bits >> shift) & 0xFF));
    }
}

void WriteAmf0Bool(std::vector<uint8_t>& out, bool v) {
    out.push_back(0x01);
    out.push_back(v ? 0x01 : 0x00);
}

void WriteAmf0String(std::vector<uint8_t>& out, const std::string& s) {
    out.push_back(0x02);
    const uint16_t len = static_cast<uint16_t>(std::min<size_t>(s.size(), 65535));
    AppendBE16(out, len);
    out.insert(out.end(), s.begin(), s.begin() + len);
}

void WriteAmf0Null(std::vector<uint8_t>& out) {
    out.push_back(0x05);
}

void WriteAmf0PropName(std::vector<uint8_t>& out, const std::string& key) {
    const uint16_t len = static_cast<uint16_t>(std::min<size_t>(key.size(), 65535));
    AppendBE16(out, len);
    out.insert(out.end(), key.begin(), key.begin() + len);
}

void WriteAmf0ObjectStart(std::vector<uint8_t>& out) {
    out.push_back(0x03);
}

void WriteAmf0ObjectEnd(std::vector<uint8_t>& out) {
    out.push_back(0x00);
    out.push_back(0x00);
    out.push_back(0x09);
}

void WriteAmf0EcmaArrayStart(std::vector<uint8_t>& out, uint32_t count) {
    out.push_back(0x08);
    AppendBE32(out, count);
}

void WriteAmf0StrictArrayStart(std::vector<uint8_t>& out, uint32_t count) {
    out.push_back(0x0A);
    AppendBE32(out, count);
}

void WriteAmf0PropString(std::vector<uint8_t>& out, const std::string& key, const std::string& val) {
    WriteAmf0PropName(out, key);
    WriteAmf0String(out, val);
}

void WriteAmf0PropNumber(std::vector<uint8_t>& out, const std::string& key, double val) {
    WriteAmf0PropName(out, key);
    WriteAmf0Number(out, val);
}

void WriteAmf0PropBool(std::vector<uint8_t>& out, const std::string& key, bool val) {
    WriteAmf0PropName(out, key);
    WriteAmf0Bool(out, val);
}

// ---- Minimal AMF0 Decoder (for server _result / _error / onStatus replies) ----

struct Amf0Value {
    enum class Kind { Null, Number, Bool, String, Object } kind = Kind::Null;
    double numVal = 0.0;
    bool boolVal = false;
    std::string strVal;
    std::unordered_map<std::string, std::string> flatProps; // flattened string props for code/description
};

bool ParseAmf0Value(const uint8_t* data, size_t size, size_t& pos, Amf0Value& out, int depth = 0) {
    if (pos >= size || depth > 8) return false;
    const uint8_t marker = data[pos++];
    switch (marker) {
        case 0x00: { // Number
            if (pos + 8 > size) return false;
            uint64_t bits = 0;
            for (int i = 0; i < 8; ++i) {
                bits = (bits << 8) | data[pos++];
            }
            double v = 0.0;
            std::memcpy(&v, &bits, sizeof(v));
            out.kind = Amf0Value::Kind::Number;
            out.numVal = v;
            return true;
        }
        case 0x01: { // Boolean
            if (pos + 1 > size) return false;
            out.kind = Amf0Value::Kind::Bool;
            out.boolVal = (data[pos++] != 0);
            return true;
        }
        case 0x02: { // String
            if (pos + 2 > size) return false;
            const uint16_t len = ReadBE16(data + pos);
            pos += 2;
            if (pos + len > size) return false;
            out.kind = Amf0Value::Kind::String;
            out.strVal.assign(reinterpret_cast<const char*>(data + pos), len);
            pos += len;
            return true;
        }
        case 0x03: // Object
        case 0x08: { // ECMA Array
            if (marker == 0x08) {
                if (pos + 4 > size) return false;
                pos += 4; // approximate count
            }
            out.kind = Amf0Value::Kind::Object;
            while (pos + 3 <= size) {
                if (data[pos] == 0x00 && data[pos + 1] == 0x00 && data[pos + 2] == 0x09) {
                    pos += 3;
                    return true;
                }
                const uint16_t keyLen = ReadBE16(data + pos);
                pos += 2;
                if (pos + keyLen > size) return false;
                std::string key(reinterpret_cast<const char*>(data + pos), keyLen);
                pos += keyLen;
                Amf0Value val{};
                if (!ParseAmf0Value(data, size, pos, val, depth + 1)) return false;
                if (val.kind == Amf0Value::Kind::String) {
                    out.flatProps[key] = val.strVal;
                } else if (val.kind == Amf0Value::Kind::Number) {
                    out.flatProps[key] = std::to_string(val.numVal);
                }
            }
            return true;
        }
        case 0x05: // Null
        case 0x06: // Undefined
            out.kind = Amf0Value::Kind::Null;
            return true;
        case 0x0A: { // Strict Array
            if (pos + 4 > size) return false;
            const uint32_t count = ReadBE32(data + pos);
            pos += 4;
            out.kind = Amf0Value::Kind::Null;
            for (uint32_t i = 0; i < count; ++i) {
                Amf0Value ignored{};
                if (!ParseAmf0Value(data, size, pos, ignored, depth + 1)) return false;
            }
            return true;
        }
        case 0x0C: { // Long String
            if (pos + 4 > size) return false;
            const uint32_t len = ReadBE32(data + pos);
            pos += 4;
            if (pos + len > size) return false;
            out.kind = Amf0Value::Kind::String;
            out.strVal.assign(reinterpret_cast<const char*>(data + pos), len);
            pos += len;
            return true;
        }
        default:
            return false;
    }
}

struct Amf0Command {
    std::string name;
    double txId = 0.0;
    std::vector<Amf0Value> args;
};

bool ParseAmf0Command(const std::vector<uint8_t>& payload, Amf0Command& out) {
    size_t pos = 0;
    Amf0Value cmdName{};
    if (!ParseAmf0Value(payload.data(), payload.size(), pos, cmdName) ||
        cmdName.kind != Amf0Value::Kind::String) {
        return false;
    }
    out.name = cmdName.strVal;

    Amf0Value tx{};
    if (pos < payload.size() && ParseAmf0Value(payload.data(), payload.size(), pos, tx) &&
        tx.kind == Amf0Value::Kind::Number) {
        out.txId = tx.numVal;
    }

    while (pos < payload.size()) {
        Amf0Value arg{};
        if (!ParseAmf0Value(payload.data(), payload.size(), pos, arg)) {
            break;
        }
        out.args.push_back(std::move(arg));
    }
    return true;
}

// ---- URL Parsing ----

struct ParsedRtmpEndpoint {
    bool useTls = false;
    std::string host;
    uint16_t port = 1935;
    std::string app;
    std::string tcUrl;
    std::string publishName;
    std::string masked;
};

bool ParseRtmpEndpoint(
    const std::string& rawUrl,
    const std::string& explicitKey,
    ParsedRtmpEndpoint& out,
    std::string& errorOut) {
    auto trim = [](std::string s) {
        const size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return std::string{};
        const size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    };

    std::string url = trim(rawUrl);
    std::string key = trim(explicitKey);
    if (url.empty()) {
        errorOut = "RTMP server URL is empty.";
        return false;
    }

    std::string scheme;
    size_t restStart = 0;
    if (url.rfind("rtmps://", 0) == 0 || url.rfind("RTMPS://", 0) == 0) {
        out.useTls = true;
        out.port = 443;
        scheme = "rtmps";
        restStart = 8;
    } else if (url.rfind("rtmp://", 0) == 0 || url.rfind("RTMP://", 0) == 0) {
        out.useTls = false;
        out.port = 1935;
        scheme = "rtmp";
        restStart = 7;
    } else {
        errorOut = "Stream URL must start with rtmp:// or rtmps://";
        return false;
    }

    const size_t slashPos = url.find('/', restStart);
    if (slashPos == std::string::npos) {
        errorOut = "Stream URL is missing application path (e.g. rtmp://a.rtmp.youtube.com/live2).";
        return false;
    }

    const std::string hostPort = url.substr(restStart, slashPos - restStart);
    const std::string pathPart = url.substr(slashPos + 1);
    if (hostPort.empty()) {
        errorOut = "Stream URL is missing hostname.";
        return false;
    }

    const size_t colonPos = hostPort.rfind(':');
    if (colonPos != std::string::npos && hostPort.find(']') == std::string::npos) {
        out.host = hostPort.substr(0, colonPos);
        try {
            unsigned long p = std::stoul(hostPort.substr(colonPos + 1));
            if (p == 0 || p > 65535) {
                errorOut = "Invalid port in stream URL.";
                return false;
            }
            out.port = static_cast<uint16_t>(p);
        } catch (...) {
            errorOut = "Invalid port in stream URL.";
            return false;
        }
    } else {
        out.host = hostPort;
    }

    std::string cleanPath = pathPart;
    while (!cleanPath.empty() && cleanPath.back() == '/') {
        cleanPath.pop_back();
    }

    if (!key.empty()) {
        out.app = cleanPath;
        out.publishName = key;
    } else {
        // Split final path segment as stream key (e.g. rtmp://host/live2/my-key)
        const size_t lastSlash = cleanPath.rfind('/');
        if (lastSlash == std::string::npos || lastSlash == 0 || lastSlash + 1 >= cleanPath.size()) {
            errorOut = "Missing stream key. Pass --stream-key <key>, set YOUTUBE_STREAM_KEY, or append /<key> to the URL.";
            return false;
        }
        out.app = cleanPath.substr(0, lastSlash);
        out.publishName = cleanPath.substr(lastSlash + 1);
    }

    if (out.app.empty() || out.publishName.empty()) {
        errorOut = "Stream application path and stream key cannot be empty.";
        return false;
    }

    std::ostringstream tc;
    tc << scheme << "://" << out.host;
    if ((!out.useTls && out.port != 1935) || (out.useTls && out.port != 443)) {
        tc << ":" << out.port;
    }
    tc << "/" << out.app;
    out.tcUrl = tc.str();

    std::string keyTail = (out.publishName.size() > 4)
        ? out.publishName.substr(out.publishName.size() - 4)
        : "****";
    out.masked = out.tcUrl + "/****" + (out.publishName.size() > 4 ? keyTail : "");
    return true;
}

// ---- Winsock2 + Optional Windows Schannel TLS Transport ----

class ScopedWsa {
public:
    ScopedWsa() {
        WSADATA wsa{};
        ok_ = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    }
    ~ScopedWsa() {
        if (ok_) WSACleanup();
    }
    bool Ok() const { return ok_; }

private:
    bool ok_ = false;
};

class RtmpTransport {
public:
    RtmpTransport() = default;
    ~RtmpTransport() { Close(); }

    RtmpTransport(const RtmpTransport&) = delete;
    RtmpTransport& operator=(const RtmpTransport&) = delete;

    bool Connect(const std::string& host, uint16_t port, bool useTls, std::string& errorOut) {
        Close();
        useTls_ = useTls;

        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;

        addrinfo* resList = nullptr;
        const std::string portStr = std::to_string(port);
        const int gai = getaddrinfo(host.c_str(), portStr.c_str(), &hints, &resList);
        if (gai != 0 || resList == nullptr) {
            errorOut = "DNS lookup failed for '" + host + "' (error " + std::to_string(gai) + ").";
            return false;
        }

        SOCKET connectedSock = INVALID_SOCKET;
        int lastWsaErr = 0;

        for (addrinfo* rp = resList; rp != nullptr; rp = rp->ai_next) {
            SOCKET s = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
            if (s == INVALID_SOCKET) {
                lastWsaErr = WSAGetLastError();
                continue;
            }

            // Non-blocking connect with 8-second timeout
            u_long nonBlocking = 1;
            ioctlsocket(s, FIONBIO, &nonBlocking);

            int rc = ::connect(s, rp->ai_addr, static_cast<int>(rp->ai_addrlen));
            bool ok = (rc == 0);
            if (!ok && WSAGetLastError() == WSAEWOULDBLOCK) {
                fd_set writeSet{};
                fd_set errSet{};
                FD_ZERO(&writeSet);
                FD_ZERO(&errSet);
                FD_SET(s, &writeSet);
                FD_SET(s, &errSet);
                timeval tv{};
                tv.tv_sec = 8;
                tv.tv_usec = 0;
                const int sel = select(0, nullptr, &writeSet, &errSet, &tv);
                if (sel > 0 && FD_ISSET(s, &writeSet) && !FD_ISSET(s, &errSet)) {
                    int soErr = 0;
                    int soLen = sizeof(soErr);
                    if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &soLen) == 0 &&
                        soErr == 0) {
                        ok = true;
                    } else {
                        lastWsaErr = soErr;
                    }
                } else {
                    lastWsaErr = WSAETIMEDOUT;
                }
            } else if (!ok) {
                lastWsaErr = WSAGetLastError();
            }

            if (ok) {
                u_long blocking = 0;
                ioctlsocket(s, FIONBIO, &blocking);
                connectedSock = s;
                break;
            }
            closesocket(s);
        }
        freeaddrinfo(resList);

        if (connectedSock == INVALID_SOCKET) {
            errorOut = "TCP connect to " + host + ":" + portStr + " failed (WSA error " +
                       std::to_string(lastWsaErr) + ").";
            return false;
        }

        sock_ = connectedSock;
        BOOL noDelay = TRUE;
        setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
        BOOL keepAlive = TRUE;
        setsockopt(sock_, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&keepAlive), sizeof(keepAlive));
        int sndBuf = 1024 * 1024;
        setsockopt(sock_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndBuf), sizeof(sndBuf));
        DWORD timeoutMs = 10000;
        setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
        setsockopt(sock_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

        if (useTls_) {
            if (!PerformSchannelHandshake(host, errorOut)) {
                Close();
                return false;
            }
        }
        return true;
    }

    void Close() {
        if (tlsCtxValid_ && sock_ != INVALID_SOCKET) {
            DWORD shutdownType = SCHANNEL_SHUTDOWN;
            SecBuffer sb{ sizeof(shutdownType), SECBUFFER_TOKEN, &shutdownType };
            SecBufferDesc sbd{ SECBUFFER_VERSION, 1, &sb };
            if (ApplyControlToken(&tlsCtx_, &sbd) == SEC_E_OK) {
                SecBuffer outBuf{ 0, SECBUFFER_TOKEN, nullptr };
                SecBufferDesc outDesc{ SECBUFFER_VERSION, 1, &outBuf };
                DWORD ctxAttr = 0;
                const DWORD flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT |
                                    ISC_REQ_CONFIDENTIALITY | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
                SECURITY_STATUS st = InitializeSecurityContextW(
                    &credHandle_, &tlsCtx_, nullptr, flags, 0, 0, nullptr, 0, nullptr, &outDesc, &ctxAttr, nullptr);
                if (SUCCEEDED(st) && outBuf.pvBuffer != nullptr && outBuf.cbBuffer > 0) {
                    SendAllRaw(static_cast<const uint8_t*>(outBuf.pvBuffer), outBuf.cbBuffer);
                    FreeContextBuffer(outBuf.pvBuffer);
                }
            }
        }
        if (tlsCtxValid_) {
            DeleteSecurityContext(&tlsCtx_);
            tlsCtxValid_ = false;
        }
        if (credValid_) {
            FreeCredentialsHandle(&credHandle_);
            credValid_ = false;
        }
        if (sock_ != INVALID_SOCKET) {
            shutdown(sock_, SD_BOTH);
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
        tlsEncBuf_.clear();
        tlsPlainBuf_.clear();
        tlsPlainOffset_ = 0;
    }

    bool SendAll(const uint8_t* data, size_t len, uint64_t* outWireBytes = nullptr) {
        if (sock_ == INVALID_SOCKET) return false;
        if (!useTls_) {
            if (!SendAllRaw(data, len)) return false;
            if (outWireBytes != nullptr) *outWireBytes += len;
            return true;
        }

        size_t offset = 0;
        while (offset < len) {
            const size_t chunk = std::min<size_t>(len - offset, streamSizes_.cbMaximumMessage);
            const size_t totalSize = streamSizes_.cbHeader + chunk + streamSizes_.cbTrailer;
            if (tlsSendScratch_.size() < totalSize) {
                tlsSendScratch_.resize(totalSize);
            }
            std::memcpy(tlsSendScratch_.data() + streamSizes_.cbHeader, data + offset, chunk);

            SecBuffer bufs[4]{};
            bufs[0] = { streamSizes_.cbHeader, SECBUFFER_STREAM_HEADER, tlsSendScratch_.data() };
            bufs[1] = { static_cast<unsigned long>(chunk), SECBUFFER_DATA, tlsSendScratch_.data() + streamSizes_.cbHeader };
            bufs[2] = { streamSizes_.cbTrailer, SECBUFFER_STREAM_TRAILER, tlsSendScratch_.data() + streamSizes_.cbHeader + chunk };
            bufs[3] = { 0, SECBUFFER_EMPTY, nullptr };
            SecBufferDesc desc{ SECBUFFER_VERSION, 4, bufs };

            SECURITY_STATUS st = EncryptMessage(&tlsCtx_, 0, &desc, 0);
            if (st != SEC_E_OK) {
                return false;
            }
            const size_t wireLen = bufs[0].cbBuffer + bufs[1].cbBuffer + bufs[2].cbBuffer;
            if (!SendAllRaw(tlsSendScratch_.data(), wireLen)) {
                return false;
            }
            if (outWireBytes != nullptr) *outWireBytes += wireLen;
            offset += chunk;
        }
        return true;
    }

    bool RecvExact(uint8_t* dst, size_t len) {
        if (sock_ == INVALID_SOCKET) return false;
        if (!useTls_) {
            size_t got = 0;
            while (got < len) {
                const int n = ::recv(sock_, reinterpret_cast<char*>(dst + got),
                                     static_cast<int>(len - got), 0);
                if (n <= 0) return false;
                got += static_cast<size_t>(n);
                totalBytesReceived_ += static_cast<uint64_t>(n);
            }
            return true;
        }

        size_t copied = 0;
        while (copied < len) {
            const size_t avail = tlsPlainBuf_.size() - tlsPlainOffset_;
            if (avail > 0) {
                const size_t take = std::min(avail, len - copied);
                std::memcpy(dst + copied, tlsPlainBuf_.data() + tlsPlainOffset_, take);
                tlsPlainOffset_ += take;
                copied += take;
                if (tlsPlainOffset_ == tlsPlainBuf_.size()) {
                    tlsPlainBuf_.clear();
                    tlsPlainOffset_ = 0;
                }
                continue;
            }
            if (!DecryptNextTlsRecord()) {
                return false;
            }
        }
        totalBytesReceived_ += len;
        return true;
    }

    bool HasReadableData(int timeoutMs) const {
        if (sock_ == INVALID_SOCKET) return false;
        if (useTls_ && (tlsPlainOffset_ < tlsPlainBuf_.size() || !tlsEncBuf_.empty())) {
            return true;
        }
        fd_set readSet{};
        FD_ZERO(&readSet);
        FD_SET(sock_, &readSet);
        timeval tv{};
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
        return select(0, &readSet, nullptr, nullptr, &tv) > 0;
    }

    uint64_t TotalBytesReceived() const { return totalBytesReceived_; }

private:
    bool SendAllRaw(const uint8_t* data, size_t len) {
        size_t sent = 0;
        while (sent < len) {
            const int n = ::send(sock_, reinterpret_cast<const char*>(data + sent),
                                 static_cast<int>(len - sent), 0);
            if (n <= 0) return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    bool PerformSchannelHandshake(const std::string& host, std::string& errorOut) {
        SCHANNEL_CRED cred{};
        cred.dwVersion = SCHANNEL_CRED_VERSION;
        cred.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;

        TimeStamp expiry{};
        SECURITY_STATUS st = AcquireCredentialsHandleW(
            nullptr,
            const_cast<LPWSTR>(UNISP_NAME_W),
            SECPKG_CRED_OUTBOUND,
            nullptr,
            &cred,
            nullptr,
            nullptr,
            &credHandle_,
            &expiry);
        if (st != SEC_E_OK) {
            errorOut = "Schannel AcquireCredentialsHandleW failed: " + FormatHResult(static_cast<HRESULT>(st));
            return false;
        }
        credValid_ = true;

        std::wstring wideHost = Utf8ToWide(host);
        const DWORD reqFlags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT |
                               ISC_REQ_CONFIDENTIALITY | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
        DWORD outFlags = 0;

        SecBuffer outBuf{ 0, SECBUFFER_TOKEN, nullptr };
        SecBufferDesc outDesc{ SECBUFFER_VERSION, 1, &outBuf };

        st = InitializeSecurityContextW(
            &credHandle_,
            nullptr,
            wideHost.data(),
            reqFlags,
            0,
            0,
            nullptr,
            0,
            &tlsCtx_,
            &outDesc,
            &outFlags,
            &expiry);
        if (st != SEC_I_CONTINUE_NEEDED) {
            errorOut = "Schannel TLS ClientHello failed: " + FormatHResult(static_cast<HRESULT>(st));
            return false;
        }
        tlsCtxValid_ = true;

        if (outBuf.pvBuffer != nullptr && outBuf.cbBuffer > 0) {
            const bool ok = SendAllRaw(static_cast<const uint8_t*>(outBuf.pvBuffer), outBuf.cbBuffer);
            FreeContextBuffer(outBuf.pvBuffer);
            if (!ok) {
                errorOut = "Failed to send TLS ClientHello to " + host;
                return false;
            }
        }

        tlsEncBuf_.clear();
        std::array<uint8_t, 16384> tmp{};

        while (st == SEC_I_CONTINUE_NEEDED || st == SEC_E_INCOMPLETE_MESSAGE) {
            if (tlsEncBuf_.empty() || st == SEC_E_INCOMPLETE_MESSAGE) {
                const int n = ::recv(sock_, reinterpret_cast<char*>(tmp.data()), static_cast<int>(tmp.size()), 0);
                if (n <= 0) {
                    errorOut = "TLS handshake interrupted by remote server (" + host + ").";
                    return false;
                }
                tlsEncBuf_.insert(tlsEncBuf_.end(), tmp.begin(), tmp.begin() + n);
            }

            SecBuffer inBufs[2]{};
            inBufs[0] = { static_cast<unsigned long>(tlsEncBuf_.size()), SECBUFFER_TOKEN, tlsEncBuf_.data() };
            inBufs[1] = { 0, SECBUFFER_EMPTY, nullptr };
            SecBufferDesc inDesc{ SECBUFFER_VERSION, 2, inBufs };

            SecBuffer outToken{ 0, SECBUFFER_TOKEN, nullptr };
            SecBufferDesc outTokenDesc{ SECBUFFER_VERSION, 1, &outToken };

            st = InitializeSecurityContextW(
                &credHandle_,
                &tlsCtx_,
                wideHost.data(),
                reqFlags,
                0,
                0,
                &inDesc,
                0,
                nullptr,
                &outTokenDesc,
                &outFlags,
                &expiry);

            if (outToken.pvBuffer != nullptr && outToken.cbBuffer > 0) {
                const bool ok = SendAllRaw(static_cast<const uint8_t*>(outToken.pvBuffer), outToken.cbBuffer);
                FreeContextBuffer(outToken.pvBuffer);
                if (!ok) {
                    errorOut = "Failed to send TLS handshake token to " + host;
                    return false;
                }
            }

            if (st == SEC_E_INCOMPLETE_MESSAGE) {
                continue;
            }

            if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED) {
                if (inBufs[1].BufferType == SECBUFFER_EXTRA && inBufs[1].cbBuffer > 0) {
                    const size_t extra = inBufs[1].cbBuffer;
                    const size_t consumed = tlsEncBuf_.size() - extra;
                    tlsEncBuf_.erase(tlsEncBuf_.begin(), tlsEncBuf_.begin() + static_cast<ptrdiff_t>(consumed));
                } else {
                    tlsEncBuf_.clear();
                }
            } else {
                errorOut = "Schannel TLS handshake with " + host + " failed: " +
                           FormatHResult(static_cast<HRESULT>(st));
                return false;
            }
        }

        st = QueryContextAttributesW(&tlsCtx_, SECPKG_ATTR_STREAM_SIZES, &streamSizes_);
        if (st != SEC_E_OK) {
            errorOut = "Schannel QueryContextAttributes(STREAM_SIZES) failed: " + FormatHResult(static_cast<HRESULT>(st));
            return false;
        }
        return true;
    }

    bool DecryptNextTlsRecord() {
        std::array<uint8_t, 16384> tmp{};
        for (;;) {
            if (!tlsEncBuf_.empty()) {
                SecBuffer bufs[4]{};
                bufs[0] = { static_cast<unsigned long>(tlsEncBuf_.size()), SECBUFFER_DATA, tlsEncBuf_.data() };
                bufs[1] = { 0, SECBUFFER_EMPTY, nullptr };
                bufs[2] = { 0, SECBUFFER_EMPTY, nullptr };
                bufs[3] = { 0, SECBUFFER_EMPTY, nullptr };
                SecBufferDesc desc{ SECBUFFER_VERSION, 4, bufs };

                SECURITY_STATUS st = DecryptMessage(&tlsCtx_, &desc, 0, nullptr);
                if (st == SEC_E_OK || st == SEC_I_RENEGOTIATE) {
                    const uint8_t* dataPtr = nullptr;
                    size_t dataLen = 0;
                    const uint8_t* extraPtr = nullptr;
                    size_t extraLen = 0;
                    for (const auto& b : bufs) {
                        if (b.BufferType == SECBUFFER_DATA && b.cbBuffer > 0) {
                            dataPtr = static_cast<const uint8_t*>(b.pvBuffer);
                            dataLen = b.cbBuffer;
                        } else if (b.BufferType == SECBUFFER_EXTRA && b.cbBuffer > 0) {
                            extraPtr = static_cast<const uint8_t*>(b.pvBuffer);
                            extraLen = b.cbBuffer;
                        }
                    }
                    if (dataPtr != nullptr && dataLen > 0) {
                        tlsPlainBuf_.insert(tlsPlainBuf_.end(), dataPtr, dataPtr + dataLen);
                    }
                    if (extraPtr != nullptr && extraLen > 0) {
                        std::vector<uint8_t> remain(extraPtr, extraPtr + extraLen);
                        tlsEncBuf_.swap(remain);
                    } else {
                        tlsEncBuf_.clear();
                    }
                    if (tlsPlainOffset_ < tlsPlainBuf_.size()) {
                        return true;
                    }
                    continue;
                }
                if (st == SEC_I_CONTEXT_EXPIRED) {
                    return false;
                }
                if (st != SEC_E_INCOMPLETE_MESSAGE) {
                    return false;
                }
            }

            const int n = ::recv(sock_, reinterpret_cast<char*>(tmp.data()), static_cast<int>(tmp.size()), 0);
            if (n <= 0) {
                return false;
            }
            tlsEncBuf_.insert(tlsEncBuf_.end(), tmp.begin(), tmp.begin() + n);
        }
    }

    SOCKET sock_ = INVALID_SOCKET;
    bool useTls_ = false;
    bool credValid_ = false;
    bool tlsCtxValid_ = false;
    CredHandle credHandle_{};
    CtxtHandle tlsCtx_{};
    SecPkgContext_StreamSizes streamSizes_{};

    std::vector<uint8_t> tlsSendScratch_;
    std::vector<uint8_t> tlsEncBuf_;
    std::vector<uint8_t> tlsPlainBuf_;
    size_t tlsPlainOffset_ = 0;
    uint64_t totalBytesReceived_ = 0;
};

// ---- RTMP 1.0 Protocol Connection (Chunking + Handshake + Commands) ----

struct RtmpMessage {
    uint32_t csid = 0;
    uint32_t timestamp = 0;
    uint8_t typeId = 0;
    uint32_t streamId = 0;
    std::vector<uint8_t> payload;
};

class RtmpClientSession {
public:
    bool ConnectAndPublish(
        const std::string& host,
        uint16_t port,
        bool useTls,
        const std::string& app,
        const std::string& tcUrl,
        const std::string& publishName,
        const RtmpPublisherConfig& cfg,
        std::string& errorOut) {
        Close();
        inChunkSize_ = 128;
        outChunkSize_ = 128;
        peerWindowAckSize_ = kWindowAckSize;
        lastAckBytes_ = 0;
        streamId_ = 1;
        inStreams_.clear();

        if (!transport_.Connect(host, port, useTls, errorOut)) {
            return false;
        }
        if (!PerformRtmpHandshake(errorOut)) {
            Close();
            return false;
        }

        // Increase outbound chunk size to 4096 bytes & advertise Window Ack Size.
        if (!SendSetChunkSize(kDefaultOutChunkSize) || !SendWindowAckSize(kWindowAckSize)) {
            errorOut = "Failed to send initial RTMP control messages.";
            Close();
            return false;
        }
        outChunkSize_ = kDefaultOutChunkSize;

        // 1. connect (txId = 1)
        {
            std::vector<uint8_t> cmd;
            WriteAmf0String(cmd, "connect");
            WriteAmf0Number(cmd, 1.0);
            WriteAmf0ObjectStart(cmd);
            WriteAmf0PropString(cmd, "app", app);
            WriteAmf0PropString(cmd, "type", "nonprivate");
            WriteAmf0PropString(cmd, "flashVer", "FMLE/3.0 (compatible; DualAMDRec/2.4)");
            WriteAmf0PropString(cmd, "tcUrl", tcUrl);
            WriteAmf0PropBool(cmd, "fpad", false);
            WriteAmf0PropNumber(cmd, "capabilities", 15.0);
            WriteAmf0PropNumber(cmd, "audioCodecs", 3191.0);
            WriteAmf0PropNumber(cmd, "videoCodecs", 252.0);
            WriteAmf0PropNumber(cmd, "videoFunction", 1.0);
            if (cfg.codec == VideoCodec::HEVC) {
                // Enhanced RTMP v1/v2 capability advertisement for YouTube Live HEVC ingest
                WriteAmf0PropName(cmd, "fourCcList");
                WriteAmf0StrictArrayStart(cmd, 1);
                WriteAmf0String(cmd, "hvc1");
            }
            WriteAmf0ObjectEnd(cmd);

            if (!SendMessage(3, 0, 20, 0, cmd.data(), cmd.size())) {
                errorOut = "Failed to send RTMP connect command.";
                Close();
                return false;
            }
        }

        Amf0Command reply{};
        if (!WaitForCommandResult(1.0, reply, errorOut)) {
            Close();
            return false;
        }

        // 2. createStream (txId = 2)
        {
            std::vector<uint8_t> cmd;
            WriteAmf0String(cmd, "createStream");
            WriteAmf0Number(cmd, 2.0);
            WriteAmf0Null(cmd);
            if (!SendMessage(3, 0, 20, 0, cmd.data(), cmd.size())) {
                errorOut = "Failed to send RTMP createStream command.";
                Close();
                return false;
            }
        }
        if (!WaitForCommandResult(2.0, reply, errorOut)) {
            Close();
            return false;
        }
        for (const auto& a : reply.args) {
            if (a.kind == Amf0Value::Kind::Number && a.numVal >= 1.0) {
                streamId_ = static_cast<uint32_t>(a.numVal);
            }
        }

        // 3. publish (txId = 3)
        {
            std::vector<uint8_t> cmd;
            WriteAmf0String(cmd, "publish");
            WriteAmf0Number(cmd, 3.0);
            WriteAmf0Null(cmd);
            WriteAmf0String(cmd, publishName);
            WriteAmf0String(cmd, "live");
            if (!SendMessage(8, 0, 20, streamId_, cmd.data(), cmd.size())) {
                errorOut = "Failed to send RTMP publish command.";
                Close();
                return false;
            }
        }
        if (!WaitForPublishStart(errorOut)) {
            Close();
            return false;
        }

        // 4. @setDataFrame -> onMetaData
        if (!SendMetaData(cfg)) {
            errorOut = "Failed to send RTMP onMetaData.";
            Close();
            return false;
        }

        connected_ = true;
        return true;
    }

    bool SendVideoTag(uint32_t timestampMs, const uint8_t* flvBody, size_t len, uint64_t* wireBytes = nullptr) {
        return SendMessage(6, timestampMs, 9, streamId_, flvBody, len, wireBytes);
    }

    bool SendAudioTag(uint32_t timestampMs, const uint8_t* flvBody, size_t len, uint64_t* wireBytes = nullptr) {
        return SendMessage(4, timestampMs, 8, streamId_, flvBody, len, wireBytes);
    }

    // Drains any pending inbound server control/ping messages without blocking.
    bool PumpInboundNonBlocking() {
        int handled = 0;
        while (handled < 8 && transport_.HasReadableData(0)) {
            RtmpMessage msg{};
            if (!ReadNextMessage(msg)) {
                return false;
            }
            if (!HandleControlMessage(msg)) {
                return false;
            }
            ++handled;
        }
        return true;
    }

    void GracefulDisconnect() {
        if (connected_) {
            std::vector<uint8_t> cmd;
            WriteAmf0String(cmd, "deleteStream");
            WriteAmf0Number(cmd, 0.0);
            WriteAmf0Null(cmd);
            WriteAmf0Number(cmd, static_cast<double>(streamId_));
            SendMessage(3, 0, 20, 0, cmd.data(), cmd.size());
        }
        Close();
    }

    void Close() {
        connected_ = false;
        transport_.Close();
    }

private:
    struct ChunkStreamState {
        uint32_t timestamp = 0;
        uint32_t timestampDelta = 0;
        uint32_t msgLen = 0;
        uint8_t msgTypeId = 0;
        uint32_t msgStreamId = 0;
        bool hasExtendedTimestamp = false;
        std::vector<uint8_t> partial;
    };

    bool PerformRtmpHandshake(std::string& errorOut) {
        std::vector<uint8_t> c0c1(1 + 1536, 0);
        c0c1[0] = 0x03; // RTMP version 3
        std::mt19937 rng(static_cast<uint32_t>(GetTickCount64()));
        for (size_t i = 9; i < c0c1.size(); ++i) {
            c0c1[i] = static_cast<uint8_t>(rng() & 0xFF);
        }
        if (!transport_.SendAll(c0c1.data(), c0c1.size())) {
            errorOut = "Failed to send RTMP handshake C0+C1.";
            return false;
        }

        uint8_t s0 = 0;
        std::vector<uint8_t> s1(1536);
        std::vector<uint8_t> s2(1536);
        if (!transport_.RecvExact(&s0, 1) ||
            !transport_.RecvExact(s1.data(), s1.size()) ||
            !transport_.RecvExact(s2.data(), s2.size())) {
            errorOut = "RTMP handshake failed: server closed connection during S0/S1/S2.";
            return false;
        }
        if (s0 != 0x03) {
            errorOut = "Unsupported RTMP protocol version from server: " + std::to_string(s0);
            return false;
        }
        if (!transport_.SendAll(s1.data(), s1.size())) {
            errorOut = "Failed to send RTMP handshake C2.";
            return false;
        }
        return true;
    }

    bool SendSetChunkSize(uint32_t chunkSize) {
        std::vector<uint8_t> payload;
        AppendBE32(payload, chunkSize & 0x7FFFFFFFu);
        return SendMessage(2, 0, 1, 0, payload.data(), payload.size());
    }

    bool SendWindowAckSize(uint32_t winSize) {
        std::vector<uint8_t> payload;
        AppendBE32(payload, winSize);
        return SendMessage(2, 0, 5, 0, payload.data(), payload.size());
    }

    bool SendAcknowledgement(uint32_t seqBytes) {
        std::vector<uint8_t> payload;
        AppendBE32(payload, seqBytes);
        return SendMessage(2, 0, 3, 0, payload.data(), payload.size());
    }

    bool SendPingResponse(uint32_t pingTimestamp) {
        std::vector<uint8_t> payload;
        AppendBE16(payload, 7); // Event Type 7 = PingResponse
        AppendBE32(payload, pingTimestamp);
        return SendMessage(2, 0, 4, 0, payload.data(), payload.size());
    }

    bool SendMetaData(const RtmpPublisherConfig& cfg) {
        std::vector<uint8_t> body;
        WriteAmf0String(body, "@setDataFrame");
        WriteAmf0String(body, "onMetaData");
        const uint32_t propCount = cfg.hasAudio ? 12u : 7u;
        WriteAmf0EcmaArrayStart(body, propCount);
        WriteAmf0PropNumber(body, "duration", 0.0);
        WriteAmf0PropNumber(body, "width", static_cast<double>(cfg.width));
        WriteAmf0PropNumber(body, "height", static_cast<double>(cfg.height));
        WriteAmf0PropNumber(body, "videodatarate", static_cast<double>(cfg.videoBitrateKbps));
        WriteAmf0PropNumber(body, "framerate", static_cast<double>(cfg.fps));
        // Standard FLV AVC = 7.0; Enhanced RTMP HEVC FourCC 'hvc1' = 0x68766331
        const double videoCodecId = (cfg.codec == VideoCodec::HEVC)
            ? static_cast<double>(0x68766331u)
            : 7.0;
        WriteAmf0PropNumber(body, "videocodecid", videoCodecId);
        if (cfg.hasAudio) {
            WriteAmf0PropNumber(body, "audiodatarate", static_cast<double>(cfg.audioBitrateBps) / 1000.0);
            WriteAmf0PropNumber(body, "audiosamplerate", static_cast<double>(cfg.audioSampleRate));
            WriteAmf0PropNumber(body, "audiosamplesize", 16.0);
            WriteAmf0PropBool(body, "stereo", cfg.audioChannels >= 2);
            WriteAmf0PropNumber(body, "audiocodecid", 10.0); // AAC
        }
        WriteAmf0PropString(body, "encoder", cfg.encoderName);
        WriteAmf0ObjectEnd(body);

        return SendMessage(4, 0, 18, streamId_, body.data(), body.size());
    }

    bool SendMessage(
        uint32_t csid,
        uint32_t timestampMs,
        uint8_t msgTypeId,
        uint32_t msgStreamId,
        const uint8_t* payload,
        size_t len,
        uint64_t* wireBytes = nullptr) {
        txBuf_.clear();
        const bool extTs = (timestampMs >= 0x00FFFFFFu);
        const uint32_t hdrTs = extTs ? 0x00FFFFFFu : timestampMs;

        // fmt = 0 (12-byte full header)
        txBuf_.push_back(static_cast<uint8_t>(csid & 0x3Fu));
        AppendBE24(txBuf_, hdrTs);
        AppendBE24(txBuf_, static_cast<uint32_t>(len));
        txBuf_.push_back(msgTypeId);
        AppendLE32(txBuf_, msgStreamId); // RTMP spec: msgStreamId is LITTLE-ENDIAN
        if (extTs) {
            AppendBE32(txBuf_, timestampMs);
        }

        size_t offset = 0;
        while (offset < len) {
            if (offset > 0) {
                // fmt = 3 continuation chunk
                txBuf_.push_back(static_cast<uint8_t>(0xC0u | (csid & 0x3Fu)));
                if (extTs) {
                    AppendBE32(txBuf_, timestampMs);
                }
            }
            const size_t chunk = std::min<size_t>(len - offset, outChunkSize_);
            txBuf_.insert(txBuf_.end(), payload + offset, payload + offset + chunk);
            offset += chunk;
        }

        return transport_.SendAll(txBuf_.data(), txBuf_.size(), wireBytes);
    }

    bool ReadNextMessage(RtmpMessage& outMsg) {
        for (;;) {
            uint8_t b0 = 0;
            if (!transport_.RecvExact(&b0, 1)) return false;

            const uint8_t fmt = static_cast<uint8_t>((b0 >> 6) & 0x03);
            uint32_t csid = b0 & 0x3Fu;
            if (csid == 0) {
                uint8_t b1 = 0;
                if (!transport_.RecvExact(&b1, 1)) return false;
                csid = 64u + b1;
            } else if (csid == 1) {
                uint8_t b12[2]{};
                if (!transport_.RecvExact(b12, 2)) return false;
                csid = 64u + b12[0] + (static_cast<uint32_t>(b12[1]) * 256u);
            }

            ChunkStreamState& st = inStreams_[csid];
            if (fmt == 0) {
                uint8_t hdr[11]{};
                if (!transport_.RecvExact(hdr, 11)) return false;
                const uint32_t ts = ReadBE24(hdr);
                st.msgLen = ReadBE24(hdr + 3);
                st.msgTypeId = hdr[6];
                st.msgStreamId = ReadLE32(hdr + 7);
                st.hasExtendedTimestamp = (ts == 0x00FFFFFFu);
                if (st.hasExtendedTimestamp) {
                    uint8_t ext[4]{};
                    if (!transport_.RecvExact(ext, 4)) return false;
                    st.timestamp = ReadBE32(ext);
                } else {
                    st.timestamp = ts;
                }
                st.timestampDelta = 0;
                st.partial.clear();
            } else if (fmt == 1) {
                uint8_t hdr[7]{};
                if (!transport_.RecvExact(hdr, 7)) return false;
                uint32_t delta = ReadBE24(hdr);
                st.msgLen = ReadBE24(hdr + 3);
                st.msgTypeId = hdr[6];
                st.hasExtendedTimestamp = (delta == 0x00FFFFFFu);
                if (st.hasExtendedTimestamp) {
                    uint8_t ext[4]{};
                    if (!transport_.RecvExact(ext, 4)) return false;
                    delta = ReadBE32(ext);
                }
                st.timestampDelta = delta;
                st.timestamp += delta;
                st.partial.clear();
            } else if (fmt == 2) {
                uint8_t hdr[3]{};
                if (!transport_.RecvExact(hdr, 3)) return false;
                uint32_t delta = ReadBE24(hdr);
                st.hasExtendedTimestamp = (delta == 0x00FFFFFFu);
                if (st.hasExtendedTimestamp) {
                    uint8_t ext[4]{};
                    if (!transport_.RecvExact(ext, 4)) return false;
                    delta = ReadBE32(ext);
                }
                st.timestampDelta = delta;
                st.timestamp += delta;
                st.partial.clear();
            } else {
                // fmt == 3: continuation or repeated message
                if (st.hasExtendedTimestamp) {
                    uint8_t ext[4]{};
                    if (!transport_.RecvExact(ext, 4)) return false;
                    const uint32_t tsVal = ReadBE32(ext);
                    if (st.partial.empty()) {
                        st.timestamp += tsVal;
                    }
                } else if (st.partial.empty()) {
                    st.timestamp += st.timestampDelta;
                }
            }

            if (st.msgLen > 16u * 1024u * 1024u) {
                return false; // Sanity cap against corrupt frames
            }

            const size_t remain = st.msgLen - st.partial.size();
            const size_t toRead = std::min<size_t>(remain, inChunkSize_);
            if (toRead > 0) {
                const size_t oldSz = st.partial.size();
                st.partial.resize(oldSz + toRead);
                if (!transport_.RecvExact(st.partial.data() + oldSz, toRead)) {
                    return false;
                }
            }

            // Periodically acknowledge received bytes if peer requested Window Ack.
            const uint64_t rxTotal = transport_.TotalBytesReceived();
            if (peerWindowAckSize_ > 0 && (rxTotal - lastAckBytes_) >= (peerWindowAckSize_ / 2)) {
                lastAckBytes_ = rxTotal;
                SendAcknowledgement(static_cast<uint32_t>(rxTotal & 0xFFFFFFFFULL));
            }

            if (st.partial.size() >= st.msgLen) {
                outMsg.csid = csid;
                outMsg.timestamp = st.timestamp;
                outMsg.typeId = st.msgTypeId;
                outMsg.streamId = st.msgStreamId;
                outMsg.payload = std::move(st.partial);
                st.partial.clear();
                return true;
            }
        }
    }

    bool HandleControlMessage(const RtmpMessage& msg) {
        if (msg.typeId == 1 && msg.payload.size() >= 4) {
            const uint32_t newSz = ReadBE32(msg.payload.data()) & 0x7FFFFFFFu;
            if (newSz >= 1 && newSz <= 16u * 1024u * 1024u) {
                inChunkSize_ = newSz;
            }
        } else if (msg.typeId == 4 && msg.payload.size() >= 6) {
            const uint16_t evType = ReadBE16(msg.payload.data());
            if (evType == 6) { // PingRequest -> echo PingResponse
                const uint32_t pingTs = ReadBE32(msg.payload.data() + 2);
                return SendPingResponse(pingTs);
            }
        } else if (msg.typeId == 5 && msg.payload.size() >= 4) {
            peerWindowAckSize_ = ReadBE32(msg.payload.data());
        } else if (msg.typeId == 6 && msg.payload.size() >= 4) {
            // Set Peer Bandwidth -> acknowledge our window size
            SendWindowAckSize(kWindowAckSize);
        }
        return true;
    }

    bool WaitForCommandResult(double expectedTxId, Amf0Command& outCmd, std::string& errorOut) {
        for (int tries = 0; tries < 64; ++tries) {
            RtmpMessage msg{};
            if (!ReadNextMessage(msg)) {
                errorOut = "RTMP server closed connection while waiting for command response.";
                return false;
            }
            if (!HandleControlMessage(msg)) {
                errorOut = "Failed responding to RTMP server control message.";
                return false;
            }
            if (msg.typeId == 20) {
                Amf0Command cmd{};
                if (ParseAmf0Command(msg.payload, cmd)) {
                    if ((cmd.name == "_result" || cmd.name == "_error") &&
                        std::fabs(cmd.txId - expectedTxId) < 0.5) {
                        if (cmd.name == "_error") {
                            std::string detail;
                            for (const auto& a : cmd.args) {
                                if (a.kind == Amf0Value::Kind::Object) {
                                    auto itCode = a.flatProps.find("code");
                                    auto itDesc = a.flatProps.find("description");
                                    if (itCode != a.flatProps.end()) detail += itCode->second;
                                    if (itDesc != a.flatProps.end()) {
                                        if (!detail.empty()) detail += " - ";
                                        detail += itDesc->second;
                                    }
                                }
                            }
                            errorOut = "RTMP server rejected command" +
                                       (detail.empty() ? "." : (": " + detail));
                            return false;
                        }
                        outCmd = std::move(cmd);
                        return true;
                    }
                }
            }
        }
        errorOut = "Timed out waiting for RTMP server _result.";
        return false;
    }

    bool WaitForPublishStart(std::string& errorOut) {
        for (int tries = 0; tries < 64; ++tries) {
            RtmpMessage msg{};
            if (!ReadNextMessage(msg)) {
                errorOut = "RTMP server closed connection while starting stream publish (check your stream key).";
                return false;
            }
            if (!HandleControlMessage(msg)) {
                errorOut = "Failed responding to RTMP control message during publish.";
                return false;
            }
            if (msg.typeId == 20) {
                Amf0Command cmd{};
                if (ParseAmf0Command(msg.payload, cmd) &&
                    (cmd.name == "onStatus" || cmd.name == "_error")) {
                    std::string code;
                    std::string desc;
                    for (const auto& a : cmd.args) {
                        if (a.kind == Amf0Value::Kind::Object) {
                            auto itC = a.flatProps.find("code");
                            auto itD = a.flatProps.find("description");
                            if (itC != a.flatProps.end()) code = itC->second;
                            if (itD != a.flatProps.end()) desc = itD->second;
                        }
                    }
                    if (code == "NetStream.Publish.Start") {
                        return true;
                    }
                    if (cmd.name == "_error" ||
                        code.find("Failed") != std::string::npos ||
                        code.find("BadName") != std::string::npos ||
                        code.find("Rejected") != std::string::npos) {
                        errorOut = "RTMP publish rejected by server" +
                                   (!code.empty() ? (": " + code) : "") +
                                   (!desc.empty() ? (" (" + desc + ")") : "");
                        return false;
                    }
                }
            }
        }
        errorOut = "Timed out waiting for NetStream.Publish.Start from RTMP server.";
        return false;
    }

    RtmpTransport transport_;
    bool connected_ = false;
    uint32_t inChunkSize_ = 128;
    uint32_t outChunkSize_ = 128;
    uint32_t peerWindowAckSize_ = kWindowAckSize;
    uint64_t lastAckBytes_ = 0;
    uint32_t streamId_ = 1;
    std::unordered_map<uint32_t, ChunkStreamState> inStreams_;
    std::vector<uint8_t> txBuf_;
};

// Build FLV video sequence header (avcC for H.264, Enhanced RTMP hvc1 for HEVC)
std::vector<uint8_t> BuildVideoSeqHeaderTag(VideoCodec codec, const std::vector<uint8_t>& cfgBytes) {
    std::vector<uint8_t> tag;
    if (codec == VideoCodec::HEVC) {
        tag.reserve(5 + cfgBytes.size());
        // Enhanced RTMP v1: IsExHeader(1)=1 | FrameType(3)=1 (keyframe) | PacketType(4)=0 (SequenceStart)
        tag.push_back(0x90);
        tag.push_back('h');
        tag.push_back('v');
        tag.push_back('c');
        tag.push_back('1');
        tag.insert(tag.end(), cfgBytes.begin(), cfgBytes.end());
    } else {
        tag.reserve(5 + cfgBytes.size());
        tag.push_back(0x17); // Keyframe (1) | AVC (7)
        tag.push_back(0x00); // AVCPacketType = Sequence Header
        tag.push_back(0x00);
        tag.push_back(0x00);
        tag.push_back(0x00); // CompositionTime = 0
        tag.insert(tag.end(), cfgBytes.begin(), cfgBytes.end());
    }
    return tag;
}

// Build FLV coded video frame tag
void BuildVideoFrameTag(
    VideoCodec codec,
    bool isKeyFrame,
    const std::vector<uint8_t>& lengthPrefixedNalus,
    std::vector<uint8_t>& outTag) {
    outTag.clear();
    if (codec == VideoCodec::HEVC) {
        outTag.reserve(8 + lengthPrefixedNalus.size());
        // Enhanced RTMP v1: IsExHeader=1 | FrameType=(1 key / 2 inter) | PacketType=1 (CodedFrames with SI24 CTS=0)
        outTag.push_back(isKeyFrame ? 0x91 : 0xA1);
        outTag.push_back('h');
        outTag.push_back('v');
        outTag.push_back('c');
        outTag.push_back('1');
        outTag.push_back(0x00);
        outTag.push_back(0x00);
        outTag.push_back(0x00); // CompositionTime = 0 (B-frames disabled)
        outTag.insert(outTag.end(), lengthPrefixedNalus.begin(), lengthPrefixedNalus.end());
    } else {
        outTag.reserve(5 + lengthPrefixedNalus.size());
        outTag.push_back(isKeyFrame ? 0x17 : 0x27);
        outTag.push_back(0x01); // AVCPacketType = NALU
        outTag.push_back(0x00);
        outTag.push_back(0x00);
        outTag.push_back(0x00); // CompositionTime = 0
        outTag.insert(outTag.end(), lengthPrefixedNalus.begin(), lengthPrefixedNalus.end());
    }
}

std::vector<uint8_t> BuildAudioSeqHeaderTag(const std::vector<uint8_t>& asc) {
    std::vector<uint8_t> tag;
    tag.reserve(2 + asc.size());
    tag.push_back(0xAF); // AAC (10) | 44kHz+ (3) | 16-bit (1) | Stereo (1)
    tag.push_back(0x00); // AACPacketType = Sequence Header
    tag.insert(tag.end(), asc.begin(), asc.end());
    return tag;
}

void BuildAudioFrameTag(const std::vector<uint8_t>& aacPayload, std::vector<uint8_t>& outTag) {
    outTag.clear();
    outTag.reserve(2 + aacPayload.size());
    outTag.push_back(0xAF);
    outTag.push_back(0x01); // AACPacketType = Raw AAC frame
    outTag.insert(outTag.end(), aacPayload.begin(), aacPayload.end());
}

} // namespace

RtmpPublisher::~RtmpPublisher() {
    Stop();
}

bool RtmpPublisher::ValidateAndMaskEndpoint(
    const std::string& serverUrl,
    const std::string& streamKey,
    std::string& outMasked,
    std::string& errorOut) {
    ParsedRtmpEndpoint ep{};
    if (!ParseRtmpEndpoint(serverUrl, streamKey, ep, errorOut)) {
        return false;
    }
    outMasked = ep.masked;
    return true;
}

bool RtmpPublisher::Start(const RtmpPublisherConfig& config, std::string& errorOut) {
    Stop();

    ParsedRtmpEndpoint ep{};
    if (!ParseRtmpEndpoint(config.serverUrl, config.streamKey, ep, errorOut)) {
        return false;
    }

    config_ = config;
    host_ = ep.host;
    port_ = ep.port;
    useTls_ = ep.useTls;
    app_ = ep.app;
    tcUrl_ = ep.tcUrl;
    publishName_ = ep.publishName;
    maskedEndpoint_ = ep.masked;

    codecConfig_ = CodecConfigData{};
    videoDecoderConfig_.clear();
    if (!config_.initialExtraData.empty()) {
        ExtractParameterSets(config_.codec, config_.initialExtraData.data(), config_.initialExtraData.size(), codecConfig_);
        if (codecConfig_.IsComplete(config_.codec)) {
            if (config_.codec == VideoCodec::HEVC) {
                BuildHevcDecoderConfig(codecConfig_, videoDecoderConfig_);
            } else {
                BuildAvcDecoderConfig(codecConfig_, videoDecoderConfig_);
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(queueMutex_);
        videoQueue_.clear();
        audioQueue_.clear();
        stopRequested_ = false;
        initialConnectDone_ = false;
        initialConnectOk_ = false;
        initialConnectError_.clear();
        fatalError_ = false;
        fatalErrorMsg_.clear();
    }
    connected_.store(false, std::memory_order_release);
    reconnecting_.store(false, std::memory_order_release);
    bytesSent_.store(0, std::memory_order_relaxed);
    videoPacketsSent_.store(0, std::memory_order_relaxed);
    audioPacketsSent_.store(0, std::memory_order_relaxed);
    droppedVideoPackets_.store(0, std::memory_order_relaxed);
    reconnectCount_.store(0, std::memory_order_relaxed);

    netThread_ = std::thread(&RtmpPublisher::NetworkThreadMain, this);

    // Wait up to 12 seconds for initial TCP/TLS/RTMP connect + publish handshake.
    {
        std::unique_lock<std::mutex> lk(queueMutex_);
        queueCv_.wait_for(lk, std::chrono::seconds(12), [this]() {
            return initialConnectDone_ || stopRequested_;
        });
        if (!initialConnectDone_) {
            errorOut = "Timed out connecting to RTMP server (" + maskedEndpoint_ + ").";
            lk.unlock();
            Stop();
            return false;
        }
        if (!initialConnectOk_) {
            errorOut = initialConnectError_.empty()
                ? ("Failed to connect to " + maskedEndpoint_)
                : initialConnectError_;
            lk.unlock();
            Stop();
            return false;
        }
    }

    return true;
}

void RtmpPublisher::EnqueueVideo(
    const uint8_t* annexBData,
    size_t size,
    int64_t pts100ns,
    bool isKeyFrameHint) {
    if (annexBData == nullptr || size == 0) return;

    bool parsedKey = false;
    std::vector<uint8_t> lengthPrefixed =
        AnnexBToLengthPrefixed(config_.codec, annexBData, size, &parsedKey);
    const bool isKey = isKeyFrameHint || parsedKey || IsAnnexBKeyFrame(config_.codec, annexBData, size);

    std::lock_guard<std::mutex> lk(queueMutex_);
    if (stopRequested_) return;

    if (isKey || videoDecoderConfig_.empty()) {
        ExtractParameterSets(config_.codec, annexBData, size, codecConfig_);
        if (codecConfig_.IsComplete(config_.codec)) {
            std::vector<uint8_t> cfgBytes;
            bool ok = (config_.codec == VideoCodec::HEVC)
                ? BuildHevcDecoderConfig(codecConfig_, cfgBytes)
                : BuildAvcDecoderConfig(codecConfig_, cfgBytes);
            if (ok && !cfgBytes.empty()) {
                videoDecoderConfig_ = std::move(cfgBytes);
            }
        }
    }

    if (lengthPrefixed.empty()) return;

    if (videoQueue_.size() >= kSoftVideoQueueLimit) {
        DropVideoAndSyncAudioLocked();
    }
    if (videoQueue_.size() >= kHardVideoQueueLimit) {
        droppedVideoPackets_.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    QueuedPacket pkt{};
    pkt.isVideo = true;
    pkt.isKeyFrame = isKey;
    pkt.pts100ns = pts100ns;
    pkt.payload = std::move(lengthPrefixed);
    videoQueue_.push_back(std::move(pkt));
    queueCv_.notify_one();
}

void RtmpPublisher::EnqueueAudio(const uint8_t* aacData, size_t size, int64_t pts100ns) {
    if (aacData == nullptr || size == 0 || !config_.hasAudio) return;

    std::lock_guard<std::mutex> lk(queueMutex_);
    if (stopRequested_) return;
    while (audioQueue_.size() >= kHardAudioQueueLimit) {
        audioQueue_.pop_front();
    }

    QueuedPacket pkt{};
    pkt.isVideo = false;
    pkt.isKeyFrame = false;
    pkt.pts100ns = pts100ns;
    pkt.payload.assign(aacData, aacData + size);
    audioQueue_.push_back(std::move(pkt));
    queueCv_.notify_one();
}

void RtmpPublisher::DropVideoAndSyncAudioLocked() {
    // Drop queued video packets up to the newest IDR keyframe AND trim audio to match that
    // keyframe's timestamp so viewers stay 100% in lip-sync after any brief upload stall.
    size_t lastKeyIdx = videoQueue_.size();
    for (size_t i = videoQueue_.size(); i > 0; --i) {
        if (videoQueue_[i - 1].isKeyFrame) {
            lastKeyIdx = i - 1;
            break;
        }
    }
    if (lastKeyIdx == videoQueue_.size() || lastKeyIdx == 0) {
        if (videoQueue_.size() >= kHardVideoQueueLimit - 16) {
            const uint64_t dropped = static_cast<uint64_t>(videoQueue_.size());
            const int64_t latestPts = videoQueue_.back().pts100ns;
            videoQueue_.clear();
            droppedVideoPackets_.fetch_add(dropped, std::memory_order_relaxed);
            while (!audioQueue_.empty() && audioQueue_.front().pts100ns < latestPts - 100'000LL) {
                audioQueue_.pop_front();
            }
        }
        return;
    }

    const int64_t keyPts = videoQueue_[lastKeyIdx].pts100ns;
    videoQueue_.erase(videoQueue_.begin(), videoQueue_.begin() + static_cast<ptrdiff_t>(lastKeyIdx));
    droppedVideoPackets_.fetch_add(static_cast<uint64_t>(lastKeyIdx), std::memory_order_relaxed);

    while (!audioQueue_.empty() && audioQueue_.front().pts100ns < keyPts) {
        audioQueue_.pop_front();
    }
}

void RtmpPublisher::Stop() {
    {
        std::lock_guard<std::mutex> lk(queueMutex_);
        stopRequested_ = true;
    }
    queueCv_.notify_all();
    if (netThread_.joinable()) {
        netThread_.join();
    }
    connected_.store(false, std::memory_order_release);
    reconnecting_.store(false, std::memory_order_release);
}

RtmpStatsSnapshot RtmpPublisher::GetStats() const {
    RtmpStatsSnapshot s{};
    s.connected = connected_.load(std::memory_order_acquire);
    s.reconnecting = reconnecting_.load(std::memory_order_acquire);
    s.bytesSent = bytesSent_.load(std::memory_order_relaxed);
    s.videoPacketsSent = videoPacketsSent_.load(std::memory_order_relaxed);
    s.audioPacketsSent = audioPacketsSent_.load(std::memory_order_relaxed);
    s.droppedVideoPackets = droppedVideoPackets_.load(std::memory_order_relaxed);
    s.reconnectCount = reconnectCount_.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(queueMutex_);
        s.queuedPackets = videoQueue_.size() + audioQueue_.size();
    }
    return s;
}

bool RtmpPublisher::HasFatalError(std::string& errorOut) const {
    std::lock_guard<std::mutex> lk(queueMutex_);
    if (!fatalError_) return false;
    errorOut = fatalErrorMsg_;
    return true;
}

void RtmpPublisher::NetworkThreadMain() {
    ScopedWsa wsa;
    if (!wsa.Ok()) {
        std::lock_guard<std::mutex> lk(queueMutex_);
        initialConnectDone_ = true;
        initialConnectOk_ = false;
        initialConnectError_ = "WSAStartup failed.";
        queueCv_.notify_all();
        return;
    }

    RtmpClientSession client;
    std::string connErr;
    const bool firstOk = client.ConnectAndPublish(
        host_, port_, useTls_, app_, tcUrl_, publishName_, config_, connErr);
    {
        std::lock_guard<std::mutex> lk(queueMutex_);
        initialConnectDone_ = true;
        initialConnectOk_ = firstOk;
        initialConnectError_ = connErr;
    }
    queueCv_.notify_all();

    if (!firstOk) {
        return;
    }

    connected_.store(true, std::memory_order_release);

    bool sentVideoSeq = false;
    bool sentAudioSeq = false;
    bool waitingForKeyframe = true;
    bool baseAnchored = false;
    int64_t basePts100ns = 0;
    int64_t lastSentVideoPts100ns = 0;
    bool hasSentVideo = false;
    bool hasSentAudio = false;
    uint32_t lastVideoTsMs = 0;
    uint32_t lastAudioTsMs = 0;
    uint32_t pktSincePump = 0;
    std::vector<uint8_t> flvScratch;

    auto sendSequenceHeaders = [&](const std::vector<uint8_t>& videoCfg) -> bool {
        uint64_t wire = 0;
        if (!sentVideoSeq && !videoCfg.empty()) {
            const auto vSeq = BuildVideoSeqHeaderTag(config_.codec, videoCfg);
            if (!client.SendVideoTag(0, vSeq.data(), vSeq.size(), &wire)) {
                return false;
            }
            sentVideoSeq = true;
        }
        if (config_.hasAudio && !sentAudioSeq && !config_.audioSpecificConfig.empty()) {
            const auto aSeq = BuildAudioSeqHeaderTag(config_.audioSpecificConfig);
            if (!client.SendAudioTag(0, aSeq.data(), aSeq.size(), &wire)) {
                return false;
            }
            sentAudioSeq = true;
        }
        if (wire > 0) {
            bytesSent_.fetch_add(wire, std::memory_order_relaxed);
        }
        return true;
    };

    auto handleDisconnectAndReconnect = [&]() -> bool {
        client.Close();
        connected_.store(false, std::memory_order_release);
        reconnecting_.store(true, std::memory_order_release);

        sentVideoSeq = false;
        sentAudioSeq = false;
        waitingForKeyframe = true;
        baseAnchored = false;
        basePts100ns = 0;
        lastSentVideoPts100ns = 0;
        hasSentVideo = false;
        hasSentAudio = false;
        lastVideoTsMs = 0;
        lastAudioTsMs = 0;

        std::cout << "\n";
        LogWarn("RTMP connection lost (" + maskedEndpoint_ + "); attempting auto-reconnect...");

        for (;;) {
            {
                std::unique_lock<std::mutex> lk(queueMutex_);
                if (stopRequested_) {
                    reconnecting_.store(false, std::memory_order_release);
                    return false;
                }
                // Discard stale buffered packets while offline so live stream resumes at current time.
                videoQueue_.clear();
                audioQueue_.clear();
                queueCv_.wait_for(lk, std::chrono::seconds(2), [this]() { return stopRequested_; });
                if (stopRequested_) {
                    reconnecting_.store(false, std::memory_order_release);
                    return false;
                }
            }

            std::string recErr;
            if (client.ConnectAndPublish(host_, port_, useTls_, app_, tcUrl_, publishName_, config_, recErr)) {
                reconnectCount_.fetch_add(1, std::memory_order_relaxed);
                connected_.store(true, std::memory_order_release);
                reconnecting_.store(false, std::memory_order_release);
                std::cout << "\n";
                LogInfo("RTMP reconnected -> " + maskedEndpoint_);
                return true;
            }
            LogWarn("RTMP reconnect failed (" + recErr + "); retrying in 2 s...");
        }
    };

    for (;;) {
        QueuedPacket pkt{};
        std::vector<uint8_t> videoCfgSnap;
        bool hasPkt = false;

        {
            std::unique_lock<std::mutex> lk(queueMutex_);
            auto canEmitNow = [&]() -> bool {
                if (stopRequested_) return true;
                if (waitingForKeyframe) {
                    return !videoQueue_.empty();
                }
                if (!videoQueue_.empty() && !audioQueue_.empty()) return true;
                if (!videoQueue_.empty()) return true;
                if (!audioQueue_.empty()) {
                    // Send audio promptly if within 45 ms of video; otherwise wait briefly for video interleave.
                    if (!hasSentVideo || audioQueue_.front().pts100ns <= lastSentVideoPts100ns + 450'000LL) {
                        return true;
                    }
                }
                return false;
            };

            queueCv_.wait_for(lk, std::chrono::milliseconds(25), canEmitNow);

            if (waitingForKeyframe) {
                while (!videoQueue_.empty() && !videoQueue_.front().isKeyFrame) {
                    videoQueue_.pop_front();
                }
                if (!videoQueue_.empty() && !videoDecoderConfig_.empty()) {
                    pkt = std::move(videoQueue_.front());
                    videoQueue_.pop_front();
                    videoCfgSnap = videoDecoderConfig_;
                    // Discard pre-keyframe audio so every emitted AAC packet has exact 21.33 ms spacing
                    // starting cleanly at pts >= basePts100ns (zero compressed first delta or dup 0 ms).
                    while (!audioQueue_.empty() && audioQueue_.front().pts100ns < pkt.pts100ns) {
                        audioQueue_.pop_front();
                    }
                    hasPkt = true;
                } else if (stopRequested_) {
                    break;
                }
            } else {
                // Strictly interleave video and audio in chronological PTS order on the wire.
                const bool haveV = !videoQueue_.empty();
                const bool haveA = !audioQueue_.empty();
                if (haveV && haveA) {
                    if (audioQueue_.front().pts100ns <= videoQueue_.front().pts100ns) {
                        pkt = std::move(audioQueue_.front());
                        audioQueue_.pop_front();
                    } else {
                        pkt = std::move(videoQueue_.front());
                        videoQueue_.pop_front();
                    }
                    hasPkt = true;
                } else if (haveV) {
                    pkt = std::move(videoQueue_.front());
                    videoQueue_.pop_front();
                    hasPkt = true;
                } else if (haveA) {
                    pkt = std::move(audioQueue_.front());
                    audioQueue_.pop_front();
                    hasPkt = true;
                } else if (stopRequested_) {
                    break;
                }
                if (hasPkt) {
                    videoCfgSnap = videoDecoderConfig_;
                }
            }
        }

        if (!hasPkt) {
            if (!client.PumpInboundNonBlocking()) {
                if (!handleDisconnectAndReconnect()) {
                    break;
                }
            }
            continue;
        }

        if (waitingForKeyframe) {
            if (!sendSequenceHeaders(videoCfgSnap)) {
                if (!handleDisconnectAndReconnect()) {
                    break;
                }
                continue;
            }
            basePts100ns = pkt.pts100ns;
            baseAnchored = true;
            waitingForKeyframe = false;
        }

        const int64_t rel100ns = std::max<int64_t>(0, pkt.pts100ns - basePts100ns);
        uint32_t tsMs = static_cast<uint32_t>(rel100ns / 10'000LL);
        uint64_t wire = 0;
        bool sendOk = true;

        if (pkt.isVideo) {
            if (hasSentVideo && tsMs <= lastVideoTsMs) {
                tsMs = lastVideoTsMs + 1;
            }
            lastVideoTsMs = tsMs;
            lastSentVideoPts100ns = pkt.pts100ns;
            hasSentVideo = true;
            BuildVideoFrameTag(config_.codec, pkt.isKeyFrame, pkt.payload, flvScratch);
            sendOk = client.SendVideoTag(tsMs, flvScratch.data(), flvScratch.size(), &wire);
            if (sendOk) {
                videoPacketsSent_.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            if (!sentAudioSeq) {
                continue;
            }
            if (hasSentAudio && tsMs <= lastAudioTsMs) {
                tsMs = lastAudioTsMs + 1;
            }
            lastAudioTsMs = tsMs;
            hasSentAudio = true;
            BuildAudioFrameTag(pkt.payload, flvScratch);
            sendOk = client.SendAudioTag(tsMs, flvScratch.data(), flvScratch.size(), &wire);
            if (sendOk) {
                audioPacketsSent_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        if (wire > 0) {
            bytesSent_.fetch_add(wire, std::memory_order_relaxed);
        }

        if (sendOk && (++pktSincePump >= 16)) {
            pktSincePump = 0;
            sendOk = client.PumpInboundNonBlocking();
        }

        if (!sendOk) {
            if (!handleDisconnectAndReconnect()) {
                break;
            }
        }
    }

    client.GracefulDisconnect();
    connected_.store(false, std::memory_order_release);
}

} // namespace dualamd
