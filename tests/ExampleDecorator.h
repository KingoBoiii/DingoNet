#pragma once

#include <DingoNet/Transport.h>

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace Dingo::Net::Example
{

	// A worked TransportDecorator: counts the packets and bytes that cross it, per Delivery on the way out and per
	// peer on the way in. It overrides Send and Poll only; Disconnect, Close, Describe, Capabilities and the
	// session-start test forward to the inner transport.
	class MetricsTransport final : public TransportDecorator
	{
	public:
		struct Tally
		{
			uint64_t Packets = 0;
			uint64_t Bytes = 0;
		};

		explicit MetricsTransport(std::unique_ptr<Transport> inner) : TransportDecorator(std::move(inner)) {}

		void Send(PeerId to, std::span<const uint8_t> data, Delivery delivery) override
		{
			Tally& tally = m_Sent[static_cast<size_t>(delivery)];
			tally.Packets++;
			tally.Bytes += data.size();
			TransportDecorator::Send(to, data, delivery);
		}

		void Poll(std::vector<Packet>& packets, std::vector<PeerEvent>& events) override
		{
			const size_t first = packets.size();
			TransportDecorator::Poll(packets, events);
			for (size_t i = first; i < packets.size(); i++)
			{
				Tally& tally = m_Received[packets[i].From];
				tally.Packets++;
				tally.Bytes += packets[i].Data.size();
			}
		}

		Tally Sent(Delivery delivery) const { return m_Sent[static_cast<size_t>(delivery)]; }

		Tally ReceivedFrom(PeerId peer) const
		{
			const auto it = m_Received.find(peer);
			return it == m_Received.end() ? Tally{} : it->second;
		}

	private:
		std::array<Tally, 3> m_Sent{};
		std::map<PeerId, Tally> m_Received;
	};

}
