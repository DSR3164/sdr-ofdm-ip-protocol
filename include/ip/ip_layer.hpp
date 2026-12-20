#pragma once

#include "common.hpp"

#include <chrono>
#include <cstdint>
#include <vector>

constexpr size_t MAX_IP_PACKET_SIZE = 1600;
constexpr uint16_t FRAME_MAGIC = 0x1F35;

enum class FrameType : uint8_t
{
    JOIN = 0x01,
    JOIN_ACK = 0x02,
    JOIN_NACK = 0x03,
    DATA = 0x04,
    DISCONNECT = 0x05,
};

constexpr uint8_t FLAG_LAST = 0x01;
constexpr uint8_t FLAG_FIRST = 0x02;

constexpr uint16_t BS_RNTI = 0x0000;
constexpr uint16_t MIN_UE_RNTI = 0x0001;
constexpr uint16_t MAX_UE_RNTI = 0xFFFE;
constexpr uint16_t BROADCAST_RNTI = 0xFFFF;
constexpr uint16_t UNASSIGNED_RNTI = 0xFFFF;

constexpr uint32_t IP_NETWORK = 0x0A000000; // 10.0.0.0
constexpr uint8_t MIN_UE_IP = 2;
constexpr uint8_t MAX_UE_IP = 254;

#pragma pack(push, 1)
struct FrameHeader {
    uint16_t magic;
    uint8_t type;
    uint16_t src_rnti;
    uint16_t dest_rnti;
    uint16_t seq;
    uint16_t length;
    uint8_t flags;
};

struct JoinPayload {
    uint32_t user_token;
    uint32_t auth_key;
};

struct DisconnectPayload {
    uint16_t rnti;
    uint16_t reason;
};

struct JoinAckPayload {
    uint32_t user_token;
    uint16_t assigned_rnti;
    uint32_t assigned_ip; // in network byte order
    uint32_t netmask;     // in network byte order
    uint32_t gateway;     // in network byte order
};
#pragma pack(pop)

struct ClientSession {
    uint16_t rnti;
    uint32_t user_token;
    uint32_t ip; // in network byte order
    std::chrono::steady_clock::time_point last_seen;
};

struct ClientInfo {
    uint16_t rnti;
    uint32_t user_token;
    uint32_t ip; // network byte order
};

std::vector<ClientInfo> get_clients_snapshot();

struct ReassemblyBuffer {
    std::vector<uint8_t> data;
    uint16_t last_seq = 0;
    bool active = false;
    std::chrono::steady_clock::time_point last_update;
};

struct IP {
    std::atomic<bool> back_running = true;
    std::atomic<bool> ready_buf = false;
    std::atomic<ssize_t> nbytes = 0;
    std::vector<uint8_t> buffer;
    std::vector<uint8_t> raw_bits;
    std::vector<uint8_t> frame_bits;

    size_t seq = 0;
    size_t id = 0;
};

std::vector<ScheduledFrame> encode_ip_packet(std::vector<uint8_t> payload, uint16_t src, uint16_t dest, uint16_t &seq, size_t mtu, const PunctConfig &punct);

void run_tun_tx(SharedData &data);
void run_tun_rx(SharedData &data);
