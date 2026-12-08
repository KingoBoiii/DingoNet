#pragma once

#include "DingoNet/Transport.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace Dingo::Net::Testing
{

	struct ConformanceRig
	{
		std::unique_ptr<Transport> Host;
		// Already pointed at Host, not yet connected.
		std::unique_ptr<Transport> Client;
	};

	struct ConformanceOptions
	{
		// Longest any one poll loop runs.
		std::chrono::milliseconds TimeCap{ 2000 };
		// The host learns of a client only from its first packet (Steam): the kit sends one probe packet before checking.
		bool HostConnectsOnFirstPacket = false;
		// False where Disconnect is silent for the other end (Steam): the kit then does not wait for its Disconnected.
		bool DisconnectNotifiesPeer = true;
	};

	struct ConformanceFailure
	{
		std::string Check;
		std::string Message;
	};

	struct ConformanceSkip
	{
		std::string Check;
		std::string Reason;
	};

	struct ConformanceResult
	{
		std::vector<ConformanceFailure> Failures;
		std::vector<ConformanceSkip> Skipped;

		bool Passed() const { return Failures.empty(); }
	};

	namespace Detail
	{

		using Clock = std::chrono::steady_clock;
		using Milliseconds = std::chrono::milliseconds;
		using Bytes = std::vector<uint8_t>;

		struct Context
		{
			ConformanceResult Result;
			std::string Check;
			// Unreliable packets may still be in flight from the check before.
			bool Dirty = false;

			void Fail(const std::string& message) { Result.Failures.push_back({ Check, message }); }
		};

		// One end of the rig; polls the transport and holds it to the event and packet order of the contract.
		struct Side
		{
			Side(Context& context, Transport& link, std::string name) : Link(&link), Ctx(&context), Name(std::move(name)) {}

			Transport* Link;
			Context* Ctx;
			std::string Name;
			std::vector<Packet> Packets;
			std::vector<PeerEvent> Events;
			std::set<PeerId> Live;
			std::set<PeerId> Gone;

			void Poll()
			{
				std::vector<Packet> packets;
				std::vector<PeerEvent> events;
				Link->Poll(packets, events);
				for (const PeerEvent& e : events)
				{
					if (e.Type != PeerEvent::Kind::Connected)
					{
						continue;
					}
					if (e.Peer == 0 || Live.contains(e.Peer) || Gone.contains(e.Peer))
					{
						Ctx->Fail(std::format("{}: Connected for peer {} that is zero, already live or was live before", Name, e.Peer));
					}
					Live.insert(e.Peer);
				}
				for (const Packet& p : packets)
				{
					if (Gone.contains(p.From))
					{
						Ctx->Fail(std::format("{}: a packet from peer {} after it was gone", Name, p.From));
					}
					else if (!Live.contains(p.From))
					{
						Ctx->Fail(std::format("{}: a packet from peer {} before its Connected", Name, p.From));
					}
				}
				for (const PeerEvent& e : events)
				{
					if (e.Type == PeerEvent::Kind::Disconnected)
					{
						if (!Live.contains(e.Peer))
						{
							Ctx->Fail(std::format("{}: Disconnected for peer {} that is not live", Name, e.Peer));
						}
						Live.erase(e.Peer);
						Gone.insert(e.Peer);
					}
				}
				std::move(packets.begin(), packets.end(), std::back_inserter(Packets));
				std::move(events.begin(), events.end(), std::back_inserter(Events));
			}

			void Disconnect(PeerId peer)
			{
				Live.erase(peer);
				Gone.insert(peer);
				Link->Disconnect(peer);
			}

			size_t Count(PeerEvent::Kind kind) const
			{
				return static_cast<size_t>(std::count_if(Events.begin(), Events.end(), [kind](const PeerEvent& e) { return e.Type == kind; }));
			}
		};

		template<typename Done>
		bool Pump(Side& a, Side& b, Done done, Milliseconds cap)
		{
			const auto deadline = Clock::now() + cap;
			while (true)
			{
				a.Poll();
				b.Poll();
				if (done())
				{
					return true;
				}
				if (Clock::now() > deadline)
				{
					return false;
				}
				std::this_thread::sleep_for(Milliseconds(1));
			}
		}

		inline void Drain(Context& ctx, Side& a, Side& b)
		{
			if (ctx.Dirty)
			{
				Pump(a, b, [] { return false; }, Milliseconds(20));
				ctx.Dirty = false;
			}
			a.Packets.clear();
			b.Packets.clear();
		}

		inline Bytes Payload(uint32_t index, size_t size)
		{
			Bytes data((std::max)(size, static_cast<size_t>(4)));
			for (size_t i = 0; i < data.size(); i++)
			{
				data[i] = i < 4 ? static_cast<uint8_t>(index >> (8 * i)) : static_cast<uint8_t>(index + i * 31 + (i >> 8));
			}
			return data;
		}

		inline uint32_t IndexOf(const Bytes& data)
		{
			uint32_t index = 0;
			for (size_t i = 0; i < 4 && i < data.size(); i++)
			{
				index |= static_cast<uint32_t>(data[i]) << (8 * i);
			}
			return index;
		}

		struct Route
		{
			Side* Tx;
			PeerId To;
			Side* Rx;
			PeerId From;
		};

		struct Connection
		{
			Side* Host;
			Side* Client;
			PeerId ToClient = 0;
			PeerId ToHost = 0;
		};

		inline bool Connect(Context& ctx, Side& host, Side& client, const ConformanceOptions& options, Connection& out)
		{
			out.Host = &host;
			out.Client = &client;
			const bool lazy = options.HostConnectsOnFirstPacket;
			const bool connected = Pump(host, client, [&] { return client.Live.size() == 1 && (lazy || host.Live.size() == 1); }, options.TimeCap);
			if (!connected)
			{
				ctx.Fail("the client and host did not both report Connected in time");
				return false;
			}
			out.ToHost = *client.Live.begin();
			if (lazy)
			{
				const Bytes probe(1, 0xC0);
				client.Link->Send(out.ToHost, probe, Delivery::Reliable);
				if (!Pump(host, client, [&] { return host.Live.size() == 1; }, options.TimeCap))
				{
					ctx.Fail("the host did not report Connected after the client's first packet");
					return false;
				}
			}
			out.ToClient = *host.Live.begin();
			if (host.Count(PeerEvent::Kind::Connected) != 1 || client.Count(PeerEvent::Kind::Connected) != 1)
			{
				ctx.Fail("expected exactly one Connected event on each end");
			}
			host.Packets.clear();
			client.Packets.clear();
			return true;
		}

		inline void CheckReliable(Context& ctx, const Route& link, const ConformanceOptions& options)
		{
			std::vector<Bytes> sent;
			for (uint32_t i = 0; i < 100; i++)
			{
				sent.push_back(Payload(i, 4 + i % 40));
			}
			sent.push_back(Payload(100, (std::min)(link.Tx->Link->Capabilities().MaxReliableBytes, static_cast<size_t>(16 * 1024))));

			Drain(ctx, *link.Tx, *link.Rx);
			const uint64_t outBefore = link.Tx->Link->BytesOut;
			const uint64_t inBefore = link.Rx->Link->BytesIn;
			for (const Bytes& data : sent)
			{
				link.Tx->Link->Send(link.To, data, Delivery::Reliable);
			}
			if (!Pump(*link.Tx, *link.Rx, [&] { return link.Rx->Packets.size() >= sent.size(); }, options.TimeCap))
			{
				ctx.Fail(std::format("{} -> {}: only {} of {} reliable packets arrived", link.Tx->Name, link.Rx->Name, link.Rx->Packets.size(), sent.size()));
				return;
			}
			if (link.Rx->Packets.size() != sent.size())
			{
				ctx.Fail(std::format("{} -> {}: {} reliable packets arrived for {} sent", link.Tx->Name, link.Rx->Name, link.Rx->Packets.size(), sent.size()));
			}
			for (size_t i = 0; i < sent.size() && i < link.Rx->Packets.size(); i++)
			{
				if (link.Rx->Packets[i].From != link.From || link.Rx->Packets[i].Data != sent[i])
				{
					ctx.Fail(std::format("{} -> {}: reliable packet {} arrived out of order, altered or from the wrong peer", link.Tx->Name, link.Rx->Name, i));
					break;
				}
			}
			if (link.Tx->Link->BytesOut <= outBefore || link.Rx->Link->BytesIn <= inBefore)
			{
				ctx.Fail(std::format("{} -> {}: BytesOut or BytesIn did not grow", link.Tx->Name, link.Rx->Name));
			}
		}

		inline void CheckUnreliable(Context& ctx, const Route& link, Delivery delivery, bool sequenced, const ConformanceOptions& options)
		{
			const TransportCapabilities caps = link.Tx->Link->Capabilities();
			std::vector<Bytes> sent;
			if (sequenced)
			{
				for (uint32_t i = 0; i < 50; i++)
				{
					sent.push_back(Payload(i, 8));
				}
			}
			else
			{
				for (uint32_t i = 0; i < 10; i++)
				{
					sent.push_back(Payload(i, (std::min)(caps.MaxUnreliableBytes, static_cast<size_t>(4 + i * 120))));
				}
				sent.push_back(Payload(10, caps.MaxUnreliableBytes));
			}

			Drain(ctx, *link.Tx, *link.Rx);
			ctx.Dirty = caps.UnreliableMayDrop;
			for (const Bytes& data : sent)
			{
				link.Tx->Link->Send(link.To, data, delivery);
			}
			if (!sequenced)
			{
				link.Tx->Link->Send(link.To, Payload(1000, caps.MaxUnreliableBytes + 1), delivery);
			}
			size_t seen = 0;
			auto lastChange = Clock::now();
			Pump(*link.Tx, *link.Rx, [&]
			{
				const auto now = Clock::now();
				if (link.Rx->Packets.size() != seen)
				{
					seen = link.Rx->Packets.size();
					lastChange = now;
				}
				return seen >= sent.size() || (caps.UnreliableMayDrop && seen > 0 && now - lastChange > Milliseconds(50));
			}, options.TimeCap);

			const auto& got = link.Rx->Packets;
			const size_t required = caps.UnreliableMayDrop ? 1 : sent.size();
			if (got.size() < required)
			{
				ctx.Fail(std::format("{} -> {}: {} of {} packets arrived", link.Tx->Name, link.Rx->Name, got.size(), sent.size()));
			}
			int64_t last = -1;
			for (const Packet& p : got)
			{
				const uint32_t index = IndexOf(p.Data);
				if (p.Data.size() > caps.MaxUnreliableBytes)
				{
					ctx.Fail(std::format("{} -> {}: a packet over MaxUnreliableBytes ({} bytes) was delivered instead of refused", link.Tx->Name, link.Rx->Name, p.Data.size()));
					return;
				}
				if (p.From != link.From || index >= sent.size() || p.Data != sent[index])
				{
					ctx.Fail(std::format("{} -> {}: a packet arrived altered or from the wrong peer", link.Tx->Name, link.Rx->Name));
					return;
				}
				if (sequenced && static_cast<int64_t>(index) <= last)
				{
					ctx.Fail(std::format("{} -> {}: sequenced packet {} arrived after {}", link.Tx->Name, link.Rx->Name, index, last));
					return;
				}
				last = static_cast<int64_t>(index);
			}
		}

		inline void CheckDisconnect(Context& ctx, Side& host, Side& client, const Connection& c, const ConformanceOptions& options)
		{
			for (uint32_t i = 0; i < 5; i++)
			{
				client.Link->Send(c.ToHost, Payload(i, 8), Delivery::Reliable);
			}
			client.Disconnect(c.ToHost);

			const bool notifies = options.DisconnectNotifiesPeer;
			const bool done = Pump(host, client, [&] { return host.Packets.size() >= 5 && (!notifies || host.Gone.contains(c.ToClient)); }, options.TimeCap);
			if (!done)
			{
				ctx.Fail(std::format("after Disconnect the host saw {} of 5 packets{}", host.Packets.size(), notifies ? " and no Disconnected in time" : ""));
				return;
			}
			for (size_t i = 0; i < 5; i++)
			{
				if (host.Packets[i].Data != Payload(static_cast<uint32_t>(i), 8))
				{
					ctx.Fail("the packets sent before Disconnect arrived out of order or altered");
					break;
				}
			}
			host.Link->Send(c.ToClient, Payload(99, 8), Delivery::Reliable);
			Pump(host, client, [] { return false; }, Milliseconds(30));
			if (host.Packets.size() != 5)
			{
				ctx.Fail("a packet arrived at the host after the last one sent before Disconnect");
			}
			if (!client.Packets.empty())
			{
				ctx.Fail("the disconnecting end received a packet from the peer it disconnected");
			}
			if (client.Count(PeerEvent::Kind::Disconnected) != 0)
			{
				ctx.Fail("Disconnect raised an event on the end that called it");
			}
		}

		inline void CheckClose(Context& ctx, Side& host, Side& client, const Connection& c, const ConformanceOptions& options)
		{
			client.Link->Close();
			client.Link->Send(c.ToHost, Payload(1, 8), Delivery::Reliable);
			client.Link->Disconnect(c.ToHost);
			std::vector<Packet> packets;
			std::vector<PeerEvent> events;
			client.Link->Poll(packets, events);
			client.Link->Close();
			if (!packets.empty() || !events.empty())
			{
				ctx.Fail("Poll after Close appended packets or events");
			}
			host.Packets.clear();
			if (options.DisconnectNotifiesPeer && !Pump(host, client, [&] { return host.Gone.contains(c.ToClient); }, options.TimeCap))
			{
				ctx.Fail("the other end did not see Disconnected after Close in time");
			}
			Pump(host, client, [] { return false; }, Milliseconds(100));
			if (!host.Packets.empty())
			{
				ctx.Fail("a packet sent after Close reached the other end");
			}
		}

	}

	inline ConformanceResult RunTransportConformance(const std::function<ConformanceRig()>& factory, const ConformanceOptions& options = {})
	{
		using namespace Detail;
		Context ctx;

		auto scenario = [&](const char* check, auto body)
		{
			ctx.Check = check;
			ConformanceRig rig = factory();
			if (!rig.Host || !rig.Client)
			{
				ctx.Fail("the factory returned no host or no client");
				return;
			}
			Side host(ctx, *rig.Host, "host");
			Side client(ctx, *rig.Client, "client");
			Connection c;
			if (Connect(ctx, host, client, options, c))
			{
				body(host, client, c);
			}
		};

		scenario("data", [&](Side& host, Side& client, const Connection& c)
		{
			for (const Side* side : { &host, &client })
			{
				const TransportCapabilities caps = side->Link->Capabilities();
				if (caps.MaxUnreliableBytes == 0 || caps.MaxUnreliableBytes > MAX_UNRELIABLE_BYTES || caps.MaxReliableBytes == 0)
				{
					ctx.Check = "capabilities";
					ctx.Fail(std::format("{}: MaxUnreliableBytes {} must be in 1..{} and MaxReliableBytes {} above 0", side->Name, caps.MaxUnreliableBytes,
						MAX_UNRELIABLE_BYTES, caps.MaxReliableBytes));
					return;
				}
			}
			const Route up{ &client, c.ToHost, &host, c.ToClient };
			const Route down{ &host, c.ToClient, &client, c.ToHost };
			for (const Route& link : { up, down })
			{
				ctx.Check = "reliable";
				CheckReliable(ctx, link, options);
				ctx.Check = "unreliable";
				CheckUnreliable(ctx, link, Delivery::Unreliable, false, options);
				ctx.Check = "unreliable-sequenced-size";
				CheckUnreliable(ctx, link, Delivery::UnreliableSequenced, false, options);
			}
			if (!client.Link->Capabilities().SequencedIsOrdered || !host.Link->Capabilities().SequencedIsOrdered)
			{
				ctx.Result.Skipped.push_back({ "unreliable-sequenced-order", "SequencedIsOrdered is false" });
				return;
			}
			ctx.Check = "unreliable-sequenced-order";
			CheckUnreliable(ctx, up, Delivery::UnreliableSequenced, true, options);
			CheckUnreliable(ctx, down, Delivery::UnreliableSequenced, true, options);
		});
		scenario("disconnect", [&](Side& host, Side& client, const Connection& c) { CheckDisconnect(ctx, host, client, c, options); });
		scenario("close", [&](Side& host, Side& client, const Connection& c) { CheckClose(ctx, host, client, c, options); });

		return std::move(ctx.Result);
	}

}
