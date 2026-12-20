#include "common.hpp"
#include "ip/crc.hpp"
#include "ip/fec_codec.hpp"
#include "ip/ip_layer.hpp"
#include "ip/ip_nat.hpp"
#include "ip/scheduled_frame.hpp"
#include "ip/tun_layer.hpp"
#include "ip/utils.hpp"

#include <SDL2/SDL_stdinc.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <linux/if.h>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <queue>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/poll.h>
#include <thread>
#include <utility>

namespace
{
    struct LinkSessionState {
      private:
        std::mutex m_state_mtx;
        std::queue<std::vector<uint8_t>> m_ctrl_tx_queue;
        std::unordered_map<uint16_t, ClientSession> m_clients_by_rnti;
        std::unordered_map<uint32_t, uint16_t> m_rnti_by_ip;
        uint16_t m_next_rnti = MIN_UE_RNTI;

        std::unordered_map<uint16_t, std::chrono::steady_clock::time_point> m_last_disc_sent;

        uint16_t allocate_rnti_locked()
        {
            for (uint32_t i = MIN_UE_RNTI; i <= MAX_UE_RNTI; ++i)
            {
                const uint16_t candidate = m_next_rnti;

                m_next_rnti = (candidate == MAX_UE_RNTI)
                                  ? MIN_UE_RNTI
                                  : candidate + 1;

                if (!m_clients_by_rnti.contains(candidate))
                    return candidate;
            }

            return UNASSIGNED_RNTI;
        }

        uint32_t allocate_ip_locked()
        {
            for (uint16_t host = MIN_UE_IP; host <= MAX_UE_IP; ++host)
            {
                uint32_t candidate = htonl(IP_NETWORK | host);

                if (!m_rnti_by_ip.contains(candidate))
                    return candidate;
            }

            return 0;
        }
      public:
        std::atomic<uint16_t> m_ue_rnti{ UNASSIGNED_RNTI };
        uint32_t m_ue_token = 0;
        std::atomic<bool> m_ue_registered{ false };
        void enqueue_ctrl_frame(std::vector<uint8_t> frame)
        {
            std::scoped_lock lock(m_state_mtx);
            m_ctrl_tx_queue.push(std::move(frame));
        }

        std::vector<uint8_t> pop_ctrl_frame()
        {
            std::vector<uint8_t> ctrl_frame;
            {
                std::scoped_lock lock(m_state_mtx);
                if (!m_ctrl_tx_queue.empty())
                {
                    ctrl_frame = std::move(m_ctrl_tx_queue.front());
                    m_ctrl_tx_queue.pop();
                }
            }

            return ctrl_frame;
        }

        uint16_t resolve_dest_rnti(uint32_t dest_ip)
        {
            std::scoped_lock lock(m_state_mtx);
            if (m_rnti_by_ip.contains(dest_ip))
                return m_rnti_by_ip[dest_ip];
            else
                return BROADCAST_RNTI;
        }

        std::optional<std::pair<uint16_t, uint32_t>> register_or_refresh_client(uint32_t user_token)
        {
            std::scoped_lock lock(m_state_mtx);
            for (auto &[cid, sess] : m_clients_by_rnti)
            {
                if (sess.user_token == user_token)
                {
                    sess.last_seen = std::chrono::steady_clock::now();
                    return std::make_pair(sess.rnti, sess.ip);
                }
            }

            auto assigned_rnti = allocate_rnti_locked();

            if (assigned_rnti == UNASSIGNED_RNTI)
            {
                logs::tun.warn("[BS] No free RNTI available");
                return std::nullopt;
            }

            auto assigned_ip = allocate_ip_locked();
            if (assigned_ip == 0)
            {
                logs::tun.warn("[BS] No free IP addresses available");
                return std::nullopt;
            }

            m_clients_by_rnti[assigned_rnti] = {
                assigned_rnti,
                user_token,
                assigned_ip,
                std::chrono::steady_clock::now()
            };

            m_last_disc_sent.erase(assigned_rnti);
            m_rnti_by_ip[assigned_ip] = assigned_rnti;

            return std::make_pair(assigned_rnti, assigned_ip);
        }

        void touch_client(uint16_t rnti)
        {
            std::scoped_lock lock(m_state_mtx);

            if (m_clients_by_rnti.contains(rnti))
                m_clients_by_rnti[rnti].last_seen = std::chrono::steady_clock::now();
        }

        void cleanup_inactive_clients(std::chrono::seconds timeout)
        {
            std::scoped_lock lock(m_state_mtx);
            auto now = std::chrono::steady_clock::now();
            auto it = m_clients_by_rnti.begin();
            while (it != m_clients_by_rnti.end())
            {
                if (now - it->second.last_seen > timeout)
                {
                    logs::tun.info("User with ip: 10.0.0.{} and rnti: {} dissconected!", (ntohl(it->second.ip) & 0xFF), it->second.rnti);
                    m_rnti_by_ip.erase(it->second.ip);
                    it = m_clients_by_rnti.erase(it);
                }
                else
                    ++it;
            }
        }

        std::vector<ClientInfo> clients_snapshot()
        {
            std::scoped_lock lock(m_state_mtx);

            std::vector<ClientInfo> clients;
            clients.reserve(m_clients_by_rnti.size());

            for (const auto &[rnti, session] : m_clients_by_rnti)
                clients.push_back({ session.rnti, session.user_token, session.ip });

            return clients;
        }

        bool has_client(uint16_t rnti)
        {
            std::scoped_lock lock(m_state_mtx);
            return m_clients_by_rnti.contains(rnti);
        }

        bool should_send_disconnect(uint16_t rnti, std::chrono::milliseconds interval = std::chrono::milliseconds(3000))
        {
            std::scoped_lock lock(m_state_mtx);
            auto now = std::chrono::steady_clock::now();

            auto it = m_last_disc_sent.find(rnti);
            if (it != m_last_disc_sent.end() && (now - it->second) < interval)
                return false;

            m_last_disc_sent[rnti] = now;
            return true;
        }
    };

    LinkSessionState g_state;

    template <typename T>
    std::vector<uint8_t> pack_control_payload(const T &msg)
    {
        std::vector<uint8_t> bytes((reinterpret_cast<const uint8_t *>(&msg)), reinterpret_cast<const uint8_t *>(&msg) + sizeof(T));
        auto crc = calculateCRC16(bytes);
        bytes.insert(bytes.end(), crc.begin(), crc.end());

        return bytes;
    }

    template <typename T>
    std::optional<T> unpack_control_payload(const uint8_t *ptr, size_t len)
    {
        if (ptr == nullptr || len < sizeof(T) + 2)
            return std::nullopt;

        std::vector<uint8_t> body(ptr, ptr + sizeof(T));
        auto expected_crc = calculateCRC16(body);

        if (expected_crc[0] != ptr[sizeof(T)] || expected_crc[1] != ptr[sizeof(T) + 1])
            return std::nullopt;
        T msg{};
        std::memcpy(&msg, ptr, sizeof(T));
        return msg;
    }

    std::vector<uint8_t> build_l2_frame(FrameType ftype, uint16_t src_rnti, uint16_t dest_rnti, uint16_t seq, uint8_t flags, const uint8_t *payload, size_t payload_len)
    {
        FrameHeader join_hdr{};
        join_hdr.magic = htons(FRAME_MAGIC);
        join_hdr.type = static_cast<uint8_t>(ftype);
        join_hdr.src_rnti = htons(src_rnti);
        join_hdr.dest_rnti = htons(dest_rnti);
        join_hdr.seq = htons(seq);
        join_hdr.length = htons(static_cast<uint16_t>(payload_len));
        join_hdr.flags = flags;

        std::vector<uint8_t> frame(sizeof(FrameHeader) + payload_len);
        memcpy(frame.data(), &join_hdr, sizeof(FrameHeader));
        if (payload != nullptr && payload_len > 0)
            memcpy(frame.data() + sizeof(FrameHeader), payload, payload_len);

        return frame;
    }

    void handle_tx_join(SharedData &data, uint16_t &packet_seq, std::chrono::steady_clock::time_point &last_join_send)
    {
        auto now = std::chrono::steady_clock::now();
        if (now - last_join_send > std::chrono::milliseconds(3000))
        {
            last_join_send = now;
            logs::tun.debug("[UE] Sending JOIN request (token 0x{:08X})...", g_state.m_ue_token);

            JoinPayload payload{ g_state.m_ue_token, 0 };
            auto p_bytes = pack_control_payload(payload);
            auto frame = build_l2_frame(FrameType::JOIN, UNASSIGNED_RNTI, BS_RNTI, packet_seq++, 0, p_bytes.data(), p_bytes.size());
            auto bits = encode_phy_frame(data.punct_cfg, frame);

            logs::tun.trace("[TX] Size: {}", bits.size());
            data.tx_queue.push({ UNASSIGNED_RNTI, true, std::move(bits) }, true);
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    void handle_tx_control(SharedData &data)
    {
        auto ctrl_frame = g_state.pop_ctrl_frame();
        if (ctrl_frame.empty())
            return;

        auto bits = encode_phy_frame(data.punct_cfg, ctrl_frame);
        data.tx_queue.push({ BROADCAST_RNTI, true, std::move(bits) }, true);
    }

    void handle_tx_data(SharedData &data, std::shared_ptr<TunDevice> tun, std::vector<uint8_t> buffer, bool is_bs, size_t mtu, uint16_t &packet_seq)
    {
        if (!is_bs && !g_state.m_ue_registered.load())
            return;
        ssize_t nbytes = tun->read_packet(buffer.data(), buffer.size());
        if (nbytes < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            logs::tun.error("[{}] Read error {}: {}", tun->get_name(), errno, strerror(errno));
            return;
        }

        if (nbytes > 0)
        {
            std::vector<uint8_t> payload(buffer.data(), buffer.data() + nbytes);

            uint16_t target_dest_rnti = BS_RNTI;
            if (is_bs && nbytes >= 20)
            {
                uint32_t dest_ip;
                std::memcpy(&dest_ip, buffer.data() + 16, sizeof(dest_ip));
                target_dest_rnti = g_state.resolve_dest_rnti(dest_ip);
            }

            uint16_t my_rnti = is_bs ? BS_RNTI : g_state.m_ue_rnti.load();
            auto pkt_frames = encode_ip_packet(std::move(payload), my_rnti, target_dest_rnti, packet_seq, mtu, data.punct_cfg);
            if (!data.tx_queue.push_ip_packet(std::move(pkt_frames)))
                logs::tun.warn("[TX] IP packet rejected (total PDU rejected on overflow: {})", data.tx_queue.dropped());
        }
    }

    void handle_rx_join(const uint8_t *payload_ptr, size_t payload_len)
    {
        auto join_req = unpack_control_payload<JoinPayload>(payload_ptr, payload_len);
        if (!join_req)
        {
            logs::tun.debug("[BS] Invalid JOIN payload or CRC mismatch, dropping");
            return;
        }

        auto reg = g_state.register_or_refresh_client(join_req->user_token);
        if (!reg)
            return;

        auto [assigned_rnti, assigned_ip] = *reg;

        logs::tun.info(
            "[BS] Valid JOIN! Token: 0x{:08X} -> RNTI={}, IP=10.0.0.{}",
            join_req->user_token,
            assigned_rnti,
            (ntohl(assigned_ip) & 0xFF)
        );

        JoinAckPayload ack_payload{};
        ack_payload.user_token = join_req->user_token;
        ack_payload.assigned_rnti = htons(assigned_rnti);
        ack_payload.assigned_ip = assigned_ip;
        ack_payload.netmask = inet_addr("255.255.255.0");
        ack_payload.gateway = inet_addr("10.0.0.1");

        auto ack_bytes = pack_control_payload(ack_payload);
        auto ack_frame = build_l2_frame(FrameType::JOIN_ACK, BS_RNTI, UNASSIGNED_RNTI, 0, 0, ack_bytes.data(), ack_bytes.size());
        g_state.enqueue_ctrl_frame(std::move(ack_frame));
    }

    void handle_rx_join_ack(SharedData &data, TunDevice &tun, const std::string &tun_name, const uint8_t *payload_ptr, size_t payload_len)
    {
        auto ack = unpack_control_payload<JoinAckPayload>(payload_ptr, payload_len);
        if (!ack)
        {
            logs::tun.debug("[UE] Invalid JOINACK payload or CRC mismatch, dropping");
            return;
        }

        if (ack->user_token == g_state.m_ue_token && !g_state.m_ue_registered.load())
        {
            uint16_t assigned = ntohs(ack->assigned_rnti);
            g_state.m_ue_rnti = assigned;
            data.my_rnti.store(assigned);

            in_addr ip_addr_struct{ ack->assigned_ip };
            in_addr mask_addr_struct{ ack->netmask };
            std::string ip_str = inet_ntoa(ip_addr_struct);
            std::string mask_str = inet_ntoa(mask_addr_struct);

            logs::tun.info(
                "[UE] Successfully registered! RNTI: {}, IP: {}/{}",
                g_state.m_ue_rnti.load(), ip_str, mask_str
            );

            tun.set_ip_and_up(ip_str, mask_str);
            enable_client(tun_name);

            g_state.m_ue_registered.store(true);
        }
        return;
    }

    void handle_rx_data(SharedData &data, TunDevice &tun, const std::string &tun_name, std::unordered_map<uint16_t, ReassemblyBuffer> &assembly_map, const FrameHeader &hdr, const uint8_t *payload_ptr, size_t payload_len, uint16_t src_rnti, uint16_t dest_rnti, bool is_bs)
    {
        uint16_t seq = ntohs(hdr.seq);
        uint16_t length = ntohs(hdr.length);

        auto &res_buf = assembly_map[src_rnti];

        if (length != payload_len)
        {
            logs::tun.warn(
                "[RX] Fragment length mismatch: header={}, actual={}, seq={}",
                length, payload_len, seq
            );
            res_buf.active = false;
            res_buf.data.clear();
            return;
        }

        if (hdr.flags & FLAG_FIRST)
        {
            logs::tun.trace("Got the first fragment, seq={}, length={}", seq, length);
            res_buf.data.clear();
            res_buf.last_seq = seq;
            res_buf.active = true;
        }
        else
        {
            if (!res_buf.active || static_cast<uint16_t>(res_buf.last_seq + 1) != seq)
            {
                res_buf.active = false;
                res_buf.data.clear();
                return;
            }
            res_buf.last_seq = seq;
        }

        res_buf.last_update = std::chrono::steady_clock::now();
        res_buf.data.insert(res_buf.data.end(), payload_ptr, payload_ptr + payload_len);

        logs::tun.trace(
            "[RX] Fragment appended: seq={}, flags={}, fragment={}, assembled={}",
            seq, hdr.flags, payload_len, res_buf.data.size()
        );

        if (hdr.flags & FLAG_LAST)
        {
            auto &full_packet = res_buf.data;
            logs::tun.trace("Got the last fragment, seq={}, length={}", seq, length);
            if (full_packet.size() > 2)
            {
                auto crc_rx = std::vector<uint8_t>(full_packet.end() - 2, full_packet.end());
                full_packet.erase(full_packet.end() - 2, full_packet.end());
                g_state.touch_client(src_rnti);

                if (calculateCRC16(full_packet) == crc_rx)
                {
                    ssize_t written = tun.write_packet(full_packet.data(), full_packet.size());
                    if (written >= 0)
                    {
                        data.snap.is_packet = true;
                        data.history.push(data.snap);
                        data.snap.reset();
                    }
                }
                else
                {
                    logs::tun.debug("[{}] DATA CRC mismatch, dropped", tun_name);
                }
            }
            res_buf.active = false;
            res_buf.data.clear();
        }
    }

    void handle_rx_disconnect(SharedData &data, uint16_t dest_rnti, std::unordered_map<uint16_t, ReassemblyBuffer> &assembly_map, const uint8_t *payload_ptr, size_t payload_len)
    {
        auto disc = unpack_control_payload<DisconnectPayload>(payload_ptr, payload_len);
        if (!disc)
        {
            logs::tun.debug("[UE] Invalid DISCONNECT payload or CRC mismatch, dropping");
            return;
        }

        uint16_t my_rnti = g_state.m_ue_rnti.load();
        if (!g_state.m_ue_registered.load() || dest_rnti != my_rnti || ntohs(disc->rnti) != my_rnti)
            return;

        logs::tun.warn("[UE] Received DISCONNECT from BS (RNTI: {}), resetting state", my_rnti);

        assembly_map.clear();
        g_state.m_ue_registered.store(false);
        g_state.m_ue_rnti.store(UNASSIGNED_RNTI);
        data.my_rnti.store(UNASSIGNED_RNTI);
    }

    bool ensure_client_registered(uint16_t src_rnti, uint8_t flags)
    {
        if (g_state.has_client(src_rnti))
            return true;

        if ((flags & FLAG_FIRST) && g_state.should_send_disconnect(src_rnti))
        {
            logs::tun.info("[BS] Unknown RNTI: {}, sending DISCONNECT", src_rnti);
            DisconnectPayload disc_payload{ htons(src_rnti), 0 };
            auto p_bytes = pack_control_payload(disc_payload);
            auto disc_frame = build_l2_frame(FrameType::DISCONNECT, BS_RNTI, src_rnti, 0, 0, p_bytes.data(), p_bytes.size());
            g_state.enqueue_ctrl_frame(std::move(disc_frame));
        }

        return false;
    }

} // namespace

std::vector<ScheduledFrame> encode_ip_packet(std::vector<uint8_t> payload, uint16_t my_rnti, uint16_t target_dest_rnti,
                                             uint16_t &packet_seq, size_t mtu, const PunctConfig &punct)
{
    if (!mtu)
        throw std::invalid_argument("zero MAC fragment size");
    auto crc = calculateCRC16(payload);
    payload.insert(payload.end(), crc.begin(), crc.end());

    size_t total_len = payload.size();
    size_t offset = 0;

    std::vector<ScheduledFrame> pkt_frames;
    while (offset < total_len)
    {
        size_t chunk_size = std::min<size_t>(mtu, total_len - offset);
        uint8_t hflag = 0;
        if (offset == 0)
            hflag |= FLAG_FIRST;
        if (offset + chunk_size >= total_len)
            hflag |= FLAG_LAST;

        auto frame = build_l2_frame(FrameType::DATA, my_rnti, target_dest_rnti, packet_seq++, hflag, payload.data() + offset, chunk_size);
        auto bits = encode_phy_frame(punct, frame);
        pkt_frames.push_back({ target_dest_rnti, false, std::move(bits) });
        offset += chunk_size;
    }

    return pkt_frames;
}

std::vector<ClientInfo> get_clients_snapshot()
{
    return g_state.clients_snapshot();
}

void run_tun_tx(SharedData &data)
{
    data.tun = std::make_shared<TunDevice>(data.tun_name);

    if (data.tun->get_fd() < 0)
    {
        logs::tun.error("[TX] Failed to create TUN device {}", data.tun_name);
        return;
    }

    data.tun_name = data.tun->get_name();
    const bool is_bs = data.ip_addr.ends_with(".1");

    if (is_bs)
    {
        if (data.tun->set_ip_and_up(data.ip_addr, "255.255.255.0"))
        {
            logs::tun.info("[BS] Started with IP {}, configuring NAT", data.ip_addr);
            enable_nat(data.tun_name);
        }
        data.my_rnti.store(BS_RNTI);
    }
    else
    {
        std::random_device rd;
        g_state.m_ue_token = static_cast<uint32_t>(rd());
        logs::tun.info("[UE] Waiting for registration with BS. Token: 0x{:08X}", g_state.m_ue_token);
        g_state.m_ue_token = static_cast<uint32_t>(rd());
        logs::tun.info("[UE] Waiting for registration with BS. Token: 0x{:08X}", g_state.m_ue_token);
    }

    const auto mtu = data.mtu;
    logs::tun.info("MTU: {}", mtu);

    if (mtu > 1)
        data.tun->set_mtu(static_cast<int>(mtu - 2));
    else
    {
        logs::tun.critical("[TX] MTU is too small: {} (minimum required: 2)", mtu);
        return;
    }

    std::vector<uint8_t> buffer(mtu, 0);
    uint16_t packet_seq = 0;

    auto last_join_send = std::chrono::steady_clock::now() - std::chrono::seconds(2);
    auto last_cleanup = std::chrono::steady_clock::now();

    auto tun = data.tun;
    while (!data.stop.load())
    {
        if (!is_bs && !g_state.m_ue_registered.load())
        {
            handle_tx_join(data, packet_seq, last_join_send);
            continue;
        }

        handle_tx_control(data);
        if (is_bs && (std::chrono::steady_clock::now() - last_cleanup) > std::chrono::seconds(5))
        {
            g_state.cleanup_inactive_clients(std::chrono::seconds(15));
            last_cleanup = std::chrono::steady_clock::now();
        }

        struct pollfd pfd = { tun->get_fd(), POLLIN, 0 };
        int ret = poll(&pfd, 1, 100);

        if (ret < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }

        if (ret == 0)
            continue;

        if (pfd.revents & POLLIN)
            handle_tx_data(data, tun, buffer, is_bs, mtu, packet_seq);
    }
}

void run_tun_rx(SharedData &data)
{
    while (!data.stop.load() && (!data.tun || data.tun->get_fd() < 0))
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

    if (data.stop.load() || !data.tun)
        return;

    auto tun = data.tun;
    const std::string &tun_name = tun->get_name();
    const bool is_bs = data.ip_addr.ends_with(".1");

    std::vector<std::vector<float>> packets;
    size_t packet = 0;
    std::vector<uint8_t> frame;
    std::unordered_map<uint16_t, ReassemblyBuffer> assembly_map;

    while (!data.stop.load())
    {
        if (packet == packets.size())
        {
            if (data.phy_ip.read(packets, true) < 0)
                break;
            packet = 0;
            if (packets.empty())
                continue;
        }
        auto &llr = packets[packet++];

        if (llr.size() < sizeof(FrameHeader) * 8)
            continue;

        auto t_start = std::chrono::steady_clock::now();
        const auto received_size = llr.size();
        llr = deinterleaving_float(llr);
        const auto deinterleaved_size = llr.size();
        llr = depuncture(llr, data.punct_cfg);
        const auto depunctured_size = llr.size();
        frame = viterbi_decoder_llr(llr);
        auto t_end = std::chrono::steady_clock::now();

        logs::tun.trace(
            "[RX] LLR={}, after depuncture={}, after deinterleave={}, decoded={}",
            received_size,
            depunctured_size,
            deinterleaved_size,
            frame.size()
        );

        auto duration = std::chrono::duration_cast<std::chrono::microseconds>(t_end - t_start).count();

        logs::tun.trace("[RX] Frame procesed for: {} us", duration);
        if (frame.size() < sizeof(FrameHeader) + 2)
            continue;

        FrameHeader hdr;
        memcpy(&hdr, frame.data(), sizeof(FrameHeader));
        if (ntohs(hdr.magic) != FRAME_MAGIC)
        {
            logs::tun.debug("[{}] Bad magic: 0x{:04X}", tun_name, ntohs(hdr.magic));
            continue;
        }

        auto type = static_cast<FrameType>(hdr.type);
        uint16_t src_rnti = ntohs(hdr.src_rnti);
        uint16_t dest_rnti = ntohs(hdr.dest_rnti);
        uint16_t payload_len = ntohs(hdr.length);

        if (frame.size() < sizeof(FrameHeader) + payload_len)
            continue;

        uint8_t *payload_ptr = frame.data() + sizeof(FrameHeader);
        uint16_t my_rnti = is_bs ? BS_RNTI : g_state.m_ue_rnti.load();

        bool is_for_me = (dest_rnti == my_rnti) || (dest_rnti == BROADCAST_RNTI) || (!is_bs && type == FrameType::JOIN_ACK && dest_rnti == UNASSIGNED_RNTI);
        if (!is_for_me)
            continue;

        switch (type)
        {
        case FrameType::JOIN:
            if (is_bs)
                handle_rx_join(payload_ptr, payload_len);
            break;
        case FrameType::JOIN_ACK:
            if (!is_bs)
                handle_rx_join_ack(data, *tun, tun_name, payload_ptr, payload_len);
            break;
        case FrameType::DISCONNECT:
            if (is_bs)
                continue;
            handle_rx_disconnect(data, dest_rnti, assembly_map, payload_ptr, payload_len);
            break;
        case FrameType::DATA:
            if (is_bs && !ensure_client_registered(src_rnti, hdr.flags))
                break;
            handle_rx_data(data, *tun, tun_name, assembly_map, hdr, payload_ptr, payload_len, src_rnti, dest_rnti, is_bs);
            break;
        default:
            break;
        }
    }
}
