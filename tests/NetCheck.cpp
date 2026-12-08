#include "NetCheck.h"
#include "TransportTestUtils.h"

#include <DingoNet/LanDiscovery.h>
#include <DingoNet/Pose.h>
#include <DingoNet/Replication.h>
#include <DingoNet/Session.h>
#include <DingoNet/TcpTransport.h>
#include <DingoNet/UdpTransport.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace Dingo::Net;
using TransportTest::Endpoint;
using TransportTest::Pattern;
using TransportTest::PumpUntil;
using TransportTest::Text;

namespace
{

	using Kind = PeerEvent::Kind;

#if defined(DN_PLATFORM_WINDOWS)
	constexpr const char* PLATFORM = "windows";
#else
	constexpr const char* PLATFORM = "linux";
#endif

	constexpr int CHECK_PACKETS = 200;

	bool SplitEndpoint(std::string_view text, std::string& address, uint16_t& port)
	{
		const size_t colon = text.rfind(':');
		if (colon == std::string_view::npos)
		{
			return false;
		}
		address = std::string(text.substr(0, colon));
		const std::string_view digits = text.substr(colon + 1);
		const auto result = std::from_chars(digits.data(), digits.data() + digits.size(), port);
		return result.ec == std::errc() && result.ptr == digits.data() + digits.size();
	}

	size_t SizeOf(int index)
	{
		switch (index)
		{
		case 0: return 0;
		case 1: return 1;
		case 2: return MAX_UNRELIABLE_BYTES;
		case 3: return 60 * 1024;
		default: return static_cast<size_t>(index * 37 % 1500);
		}
	}

	std::string PeerPlatform(const Packet& packet)
	{
		return std::string(packet.Data.begin(), packet.Data.end());
	}

	struct Opened
	{
		std::unique_ptr<Transport> Link;
		uint16_t Port = 0;
	};

	Opened OpenHost(bool udp, const std::string& address, uint16_t port, std::string& error)
	{
		if (udp)
		{
			auto host = UdpTransport::Listen(address, port, error);
			const uint16_t bound = host ? host->GetPort() : 0;
			return { std::move(host), bound };
		}
		auto host = TcpTransport::Listen(address, port, error);
		const uint16_t bound = host ? host->GetPort() : 0;
		return { std::move(host), bound };
	}

	std::unique_ptr<Transport> OpenClient(bool udp, const std::string& address, uint16_t port, std::string& error)
	{
		if (udp)
		{
			return UdpTransport::Connect(address, port, error);
		}
		return TcpTransport::Connect(address, port, error);
	}

	int RunHost(std::string_view endpoint, bool udp)
	{
		std::string address;
		uint16_t port = 0;
		if (!SplitEndpoint(endpoint, address, port))
		{
			std::printf("net-check: expected --%s-host=<ipv4>:<port>\n", udp ? "udp" : "tcp");
			return 2;
		}
		std::string error;
		Opened opened = OpenHost(udp, address, port, error);
		std::unique_ptr<Transport> host = std::move(opened.Link);
		if (!host)
		{
			std::printf("net-check host: %s\n", error.c_str());
			return 1;
		}
		std::printf("net-check host (%s): listening on %s %s:%u, waiting 60 s for a client\n", PLATFORM, udp ? "udp" : "tcp", address.c_str(), static_cast<unsigned>(opened.Port));
		std::fflush(stdout);

		Endpoint h{ host.get() };
		if (!PumpUntil({ &h }, [&] { return h.Has(Kind::Connected); }, std::chrono::milliseconds(60000)))
		{
			std::printf("net-check host: FAIL, no client connected\n");
			return 1;
		}
		const PeerId client = h.Find(Kind::Connected)->Peer;
		host->Send(client, Text(PLATFORM), Delivery::Reliable);

		size_t echoed = 0;
		std::string peerPlatform;
		const bool finished = PumpUntil({ &h }, [&]
		{
			for (; echoed < h.Packets.size(); echoed++)
			{
				if (echoed == 0)
				{
					peerPlatform = PeerPlatform(h.Packets[0]);
					continue;
				}
				host->Send(client, h.Packets[echoed].Data, Delivery::Reliable);
			}
			return h.Has(Kind::Disconnected);
		}, std::chrono::milliseconds(30000));
		const PeerEvent* gone = h.Find(Kind::Disconnected);
		std::printf("net-check host: client on %s, echoed %zu packets, %llu bytes in, %llu out, %s\n", peerPlatform.c_str(),
			echoed > 0 ? echoed - 1 : 0, static_cast<unsigned long long>(host->BytesIn), static_cast<unsigned long long>(host->BytesOut),
			finished && gone && gone->Reason == DisconnectReason::Closed ? "PASS" : "FAIL");
		return finished && echoed == CHECK_PACKETS + 1 ? 0 : 1;
	}

	int RunClient(std::string_view endpoint, bool udp)
	{
		std::string address;
		uint16_t port = 0;
		if (!SplitEndpoint(endpoint, address, port))
		{
			std::printf("net-check: expected --%s-client=<ipv4>:<port>\n", udp ? "udp" : "tcp");
			return 2;
		}
		std::string error;
		std::unique_ptr<Transport> client = OpenClient(udp, address, port, error);
		if (!client)
		{
			std::printf("net-check client: %s\n", error.c_str());
			return 1;
		}
		Endpoint c{ client.get() };
		if (!PumpUntil({ &c }, [&] { return c.Has(Kind::Connected) || c.Has(Kind::Disconnected); }, std::chrono::milliseconds(10000))
			|| !c.Has(Kind::Connected))
		{
			const PeerEvent* failed = c.Find(Kind::Disconnected);
			std::printf("net-check client: FAIL, could not connect to %s:%u (%s)\n", address.c_str(), static_cast<unsigned>(port), failed ? failed->Detail.c_str() : "no answer");
			return 1;
		}
		const PeerId host = c.Find(Kind::Connected)->Peer;
		client->Send(host, Text(PLATFORM), Delivery::Reliable);
		for (int i = 0; i < CHECK_PACKETS; i++)
		{
			client->Send(host, Pattern(SizeOf(i), static_cast<uint8_t>(i)), Delivery::Reliable);
		}

		const bool all = PumpUntil({ &c }, [&] { return c.Packets.size() >= CHECK_PACKETS + 1 || c.Has(Kind::Disconnected); }, std::chrono::milliseconds(30000));
		int intact = 0;
		for (int i = 0; i + 1 < static_cast<int>(c.Packets.size()) && i < CHECK_PACKETS; i++)
		{
			intact += c.Packets[static_cast<size_t>(i) + 1].Data == Pattern(SizeOf(i), static_cast<uint8_t>(i)) ? 1 : 0;
		}
		const std::string hostPlatform = c.Packets.empty() ? std::string("?") : PeerPlatform(c.Packets[0]);
		client->Disconnect(host);
		const bool pass = all && intact == CHECK_PACKETS;
		std::printf("net-check client (%s): host on %s, %d/%d echoed intact, %llu bytes out, %llu in, %s\n", PLATFORM, hostPlatform.c_str(), intact,
			CHECK_PACKETS, static_cast<unsigned long long>(client->BytesOut), static_cast<unsigned long long>(client->BytesIn), pass ? "PASS" : "FAIL");
		PumpUntil({ &c }, [] { return false; }, std::chrono::milliseconds(200));
		return pass ? 0 : 1;
	}

	uint16_t PortOrDefault(std::string_view text)
	{
		unsigned value = 0;
		if (!text.empty() && std::from_chars(text.data(), text.data() + text.size(), value).ec == std::errc() && value > 0 && value <= 65535)
		{
			return static_cast<uint16_t>(value);
		}
		return LAN_DEFAULT_PORT;
	}

	int RunLanHost(std::string_view portText)
	{
		LanHostParams params;
		params.Port = PortOrDefault(portText);
		params.Name = std::string("NetCheck-") + PLATFORM;
		std::string error;
		auto host = LanHost::Open(params, error);
		if (!host)
		{
			std::printf("lan host: %s\n", error.c_str());
			return 1;
		}
		std::printf("lan host '%s' answering on port %u for 60 s\n", params.Name.c_str(), static_cast<unsigned>(host->GetPort()));
		uint64_t reported = 0;
		for (int i = 0; i < 6000; i++)
		{
			host->Poll();
			if (host->Answered() != reported)
			{
				reported = host->Answered();
				std::printf("answered %llu quer%s\n", static_cast<unsigned long long>(reported), reported == 1 ? "y" : "ies");
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		return 0;
	}

	int RunLanBrowse(std::string_view portText)
	{
		LanBrowserParams params;
		params.Port = PortOrDefault(portText);
		std::string error;
		auto browser = LanBrowser::Open(params, error);
		if (!browser)
		{
			std::printf("lan browse: %s\n", error.c_str());
			return 1;
		}
		std::printf("browsing port %u by broadcast for 10 s\n", static_cast<unsigned>(params.Port));
		size_t shown = 0;
		for (int i = 0; i < 1000; i++)
		{
			browser->Poll();
			for (; shown < browser->Hosts().size(); shown++)
			{
				const LanHostInfo& info = browser->Hosts()[shown];
				std::printf("found '%s' at %s (game port %u, seats %d/%d)\n", info.Name.c_str(), info.Source.c_str(), static_cast<unsigned>(info.GamePort), info.SeatsTaken, info.SeatsMax);
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		std::printf("%zu host(s) found\n", browser->Hosts().size());
		return browser->Hosts().empty() ? 1 : 0;
	}


	using Clock = std::chrono::steady_clock;
	using Bytes = std::vector<uint8_t>;
	using RepEvent = Replicator::Event;

	constexpr uint16_t REP_PROTOCOL = 0x4E43;
	constexpr uint32_t REP_CONTENT = 0x4E455443;
	constexpr uint32_t REP_SETTINGS = 0xD1D60001;
	constexpr uint8_t REP_CONTROL_ID = 0x20;
	constexpr uint8_t REP_TRACKS_DONE = 1;
	constexpr uint16_t REP_FIRST_KIND = 100;
	constexpr int REP_INITIAL_OBJECTS = 40;
	constexpr uint16_t REP_BIG_KIND = 107;
	constexpr size_t REP_BIG_BYTES = 20000;
	constexpr uint16_t REP_TARGET_KIND = 110;
	constexpr uint16_t REP_DESPAWN_FIRST = 101;
	constexpr int REP_DESPAWNS = 3;
	constexpr uint16_t REP_LIVE_KIND = 200;
	constexpr int REP_LIVE_SPAWNS = 5;
	constexpr uint16_t REP_MINE_KIND = 300;
	constexpr int REP_TICKS = 100;
	constexpr size_t REP_HOST_TRACKED = 4;
	constexpr auto REP_TICK = std::chrono::milliseconds(50);
	constexpr auto REP_LINGER = std::chrono::milliseconds(500);
	constexpr auto REP_BUDGET = std::chrono::seconds(30);

	Bytes RepInitial(uint16_t kind)
	{
		Bytes data(kind == REP_BIG_KIND ? REP_BIG_BYTES : static_cast<size_t>(kind) * 13 % 600 + 1);
		for (size_t i = 0; i < data.size(); i++)
		{
			data[i] = static_cast<uint8_t>((kind * 31 + i) % 251);
		}
		return data;
	}

	Bytes RepSettings()
	{
		ByteWriter writer;
		writer.U32(REP_SETTINGS);
		return writer.Data();
	}

	Quat RepAxisAngle(double x, double y, double z, double angle)
	{
		const double scale = std::sin(angle * 0.5) / std::sqrt(x * x + y * y + z * z);
		return { static_cast<float>(x * scale), static_cast<float>(y * scale), static_cast<float>(z * scale), static_cast<float>(std::cos(angle * 0.5)) };
	}

	Pose<12> RepPose(NetId id, uint32_t frame)
	{
		const double t = id * 0.37 + frame * 0.11;
		Pose<12> pose;
		pose.Hip = { static_cast<float>(10.0 * std::sin(t)), static_cast<float>(3.0 * std::cos(t * 1.3)), static_cast<float>(-5.0 * std::sin(t * 0.7)) };
		pose.HipRotation = RepAxisAngle(std::sin(t), std::cos(t), 0.5, t);
		for (size_t i = 0; i < pose.BoneRotations.size(); i++)
		{
			const double bone = static_cast<double>(i);
			pose.BoneRotations[i] = RepAxisAngle(std::cos(t + bone), 0.3, std::sin(t * bone + 1.0), t * (bone + 1.0) * 0.3);
		}
		return pose;
	}

	double RepAngleDegrees(const Quat& a, const Quat& b)
	{
		const double dot = std::fabs(static_cast<double>(a.X) * b.X + static_cast<double>(a.Y) * b.Y + static_cast<double>(a.Z) * b.Z + static_cast<double>(a.W) * b.W);
		return 2.0 * std::acos((std::min)(dot, 1.0)) * 57.29577951308232;
	}

	bool RepPoseMatches(const Pose<12>& got, const Pose<12>& want)
	{
		if (std::fabs(got.Hip.X - want.Hip.X) > 0.01f || std::fabs(got.Hip.Y - want.Hip.Y) > 0.01f || std::fabs(got.Hip.Z - want.Hip.Z) > 0.01f)
		{
			return false;
		}
		if (RepAngleDegrees(got.HipRotation, want.HipRotation) > 0.3)
		{
			return false;
		}
		for (size_t i = 0; i < got.BoneRotations.size(); i++)
		{
			if (RepAngleDegrees(got.BoneRotations[i], want.BoneRotations[i]) > 1.5)
			{
				return false;
			}
		}
		return true;
	}

	struct RepRig
	{
		static ReplicationParams MakeReplicationParams()
		{
			ReplicationParams params;
			params.ChunkBytes = 4096;
			params.WriteWorldSettings = [](ByteWriter& writer) { writer.U32(REP_SETTINGS); };
			return params;
		}

		static SessionParams MakeSessionParams(const ReplicationParams& replication)
		{
			SessionParams params;
			params.MaxSlots = 2;
			params.Protocol = REP_PROTOCOL;
			params.ContentHash = WithReplication(REP_CONTENT, replication);
			return params;
		}

		RepRig() : Params(MakeReplicationParams()), S(MakeSessionParams(Params)), Rep(S, Params)
		{
			S.SetRouter(&Router);
			Rep.Register(Router);
		}

		void Pump()
		{
			S.Update();
			for (Session::Event& e : S.TakeEvents())
			{
				SessionEvents.push_back(std::move(e));
			}
			for (Session::Message& m : S.TakeMessages())
			{
				if (!m.Data.empty() && m.Data[0] == REP_CONTROL_ID)
				{
					Controls.insert(Controls.end(), m.Data.begin() + 1, m.Data.end());
					continue;
				}
				Router.Dispatch(m.Slot, m.Data, S.IsHost());
			}
			Rep.Update();
			for (RepEvent& e : Rep.TakeEvents())
			{
				Events.push_back(std::move(e));
			}
			for (TrackEntry& t : Rep.TakeTracks())
			{
				Tracks.push_back(std::move(t));
			}
		}

		template<typename Done>
		bool Wait(Clock::time_point deadline, Done done)
		{
			while (true)
			{
				Pump();
				if (done())
				{
					return true;
				}
				if (Clock::now() > deadline)
				{
					return false;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}

		bool Lost() const
		{
			for (const Session::Event& e : SessionEvents)
			{
				if (e.Type == Session::Event::Kind::Lost || e.Type == Session::Event::Kind::Rejected)
				{
					return true;
				}
			}
			return false;
		}

		std::vector<RepEvent> TakeEvents()
		{
			return std::exchange(Events, {});
		}

		MessageRouter Router;
		ReplicationParams Params;
		Session S;
		Replicator Rep;
		std::vector<Session::Event> SessionEvents;
		std::vector<RepEvent> Events;
		std::vector<TrackEntry> Tracks;
		Bytes Controls;
	};

	struct RepWorld
	{
		std::map<NetId, uint16_t> Alive;

		std::vector<NetId> OwnedBy(const RepRig& rig, int owner, size_t limit = SIZE_MAX) const
		{
			std::vector<NetId> ids;
			for (const auto& [id, kind] : Alive)
			{
				if (ids.size() < limit && rig.Rep.OwnerOf(id) == owner)
				{
					ids.push_back(id);
				}
			}
			return ids;
		}

		NetId IdOfKind(uint16_t kind) const
		{
			for (const auto& [id, aliveKind] : Alive)
			{
				if (aliveKind == kind)
				{
					return id;
				}
			}
			return NO_NET_ID;
		}
	};

	struct RepTrackCheck
	{
		int SourceSlot = 0;
		std::set<NetId> Expected;
		int Valid = 0;
		int Bad = 0;

		void Process(RepRig& rig)
		{
			for (const TrackEntry& t : rig.Tracks)
			{
				if (t.Owner != SourceSlot || !Expected.contains(t.Id))
				{
					continue;
				}
				ByteReader reader(t.Data);
				const uint32_t frame = reader.U32();
				Pose<12> pose;
				const bool ok = ReadPose(reader, pose) && reader.Remaining() == 0 && frame < REP_TICKS && RepPoseMatches(pose, RepPose(t.Id, frame));
				(ok ? Valid : Bad)++;
			}
			rig.Tracks.clear();
		}

		int Wanted() const { return REP_TICKS * static_cast<int>(Expected.size()); }
	};

	std::string RepRunTracks(RepRig& rig, const std::vector<NetId>& sendIds, RepTrackCheck& check, Clock::time_point deadline)
	{
		const Clock::time_point start = Clock::now();
		for (int tick = 0; tick < REP_TICKS; tick++)
		{
			const Clock::time_point due = start + REP_TICK * tick;
			if (!rig.Wait(deadline, [&] { check.Process(rig); return Clock::now() >= due || rig.Lost(); }) || rig.Lost())
			{
				return "connection lost or timed out during tracks";
			}
			std::vector<Bytes> buffers;
			for (NetId id : sendIds)
			{
				ByteWriter writer;
				writer.U32(static_cast<uint32_t>(tick));
				WritePose(writer, RepPose(id, static_cast<uint32_t>(tick)));
				buffers.push_back(writer.Data());
			}
			std::vector<std::pair<NetId, std::span<const uint8_t>>> entries;
			for (size_t i = 0; i < sendIds.size(); i++)
			{
				entries.emplace_back(sendIds[i], std::span<const uint8_t>(buffers[i]));
			}
			rig.Rep.SendTracks(rig.S.Now(), entries);
		}
		const Clock::time_point end = Clock::now() + REP_LINGER;
		rig.Wait(deadline, [&] { check.Process(rig); return Clock::now() >= end; });
		return {};
	}

	std::string RepVerifyTracks(const RepTrackCheck& check)
	{
		if (check.Bad > 0)
		{
			return std::to_string(check.Bad) + " track entries decoded wrong";
		}
		if (check.Valid * 10 < check.Wanted() * 9)
		{
			return "only " + std::to_string(check.Valid) + " of " + std::to_string(check.Wanted()) + " track entries arrived";
		}
		return {};
	}

	std::string RepHostScenario(const std::string& address, uint16_t port)
	{
		RepRig rig;
		std::string error;
		std::unique_ptr<UdpTransport> transport = UdpTransport::Listen(address, port, error);
		if (!transport)
		{
			return error;
		}
		const uint16_t bound = transport->GetPort();
		rig.S.StartHost(std::move(transport), "Host");
		RepWorld world;
		for (int i = 0; i < REP_INITIAL_OBJECTS; i++)
		{
			const uint16_t kind = static_cast<uint16_t>(REP_FIRST_KIND + i);
			world.Alive[rig.Rep.Spawn(kind, HOST_SLOT, RepInitial(kind))] = kind;
		}
		std::printf("net-check host (%s): replication on udp %s:%u with %d objects, waiting 60 s for a client\n", PLATFORM, address.c_str(), static_cast<unsigned>(bound), REP_INITIAL_OBJECTS);
		std::fflush(stdout);

		int clientSlot = -1;
		if (!rig.Wait(Clock::now() + std::chrono::seconds(60), [&]
		{
			for (const RepEvent& e : rig.TakeEvents())
			{
				if (e.Type == RepEvent::Kind::Synced && e.Owner > HOST_SLOT)
				{
					clientSlot = e.Owner;
				}
			}
			return clientSlot > 0;
		}))
		{
			return "no client synced";
		}
		const Clock::time_point deadline = Clock::now() + REP_BUDGET;

		for (int i = 0; i < REP_LIVE_SPAWNS; i++)
		{
			const uint16_t kind = static_cast<uint16_t>(REP_LIVE_KIND + i);
			world.Alive[rig.Rep.Spawn(kind, HOST_SLOT, RepInitial(kind))] = kind;
		}
		for (int i = 0; i < REP_DESPAWNS; i++)
		{
			const NetId id = world.IdOfKind(static_cast<uint16_t>(REP_DESPAWN_FIRST + i));
			rig.Rep.Despawn(id);
			world.Alive.erase(id);
		}
		const NetId mine = rig.Rep.Spawn(REP_MINE_KIND, clientSlot, RepInitial(REP_MINE_KIND));
		world.Alive[mine] = REP_MINE_KIND;

		const NetId target = world.IdOfKind(REP_TARGET_KIND);
		if (!rig.Wait(deadline, [&]
		{
			for (const RepEvent& e : rig.TakeEvents())
			{
				if (e.Type == RepEvent::Kind::OwnerChanged && e.Id == target && e.Owner == clientSlot)
				{
					return true;
				}
			}
			return rig.Lost();
		}) || rig.Rep.OwnerOf(target) != clientSlot)
		{
			return "the client never took ownership of the target object";
		}
		if (rig.Rep.OwnerOf(mine) != clientSlot)
		{
			return "the client-owned spawn has the wrong owner";
		}

		const std::vector<NetId> sendIds = world.OwnedBy(rig, HOST_SLOT, REP_HOST_TRACKED);
		const std::vector<NetId> clientIds = world.OwnedBy(rig, clientSlot);
		if (clientIds.size() != 2 || sendIds.size() != REP_HOST_TRACKED)
		{
			return "unexpected ownership counts after the transfer";
		}
		RepTrackCheck check;
		check.SourceSlot = clientSlot;
		check.Expected.insert(clientIds.begin(), clientIds.end());
		error = RepRunTracks(rig, sendIds, check, deadline);
		if (!error.empty())
		{
			return error;
		}
		if (!rig.Wait(deadline, [&] { check.Process(rig); return !rig.Controls.empty() || rig.Lost(); }) || rig.Controls.empty())
		{
			return "the client never finished its tracks";
		}
		check.Process(rig);
		error = RepVerifyTracks(check);
		std::printf("net-check host: tracks %d valid, %d bad of %d expected\n", check.Valid, check.Bad, check.Wanted());
		if (!error.empty())
		{
			return error;
		}

		const auto left = [&]
		{
			for (const Session::Event& e : rig.SessionEvents)
			{
				if (e.Type == Session::Event::Kind::Left && e.Slot == clientSlot)
				{
					return true;
				}
			}
			return false;
		};
		int reclaimed = 0;
		if (!rig.Wait(deadline, [&]
		{
			for (const RepEvent& e : rig.TakeEvents())
			{
				reclaimed += e.Type == RepEvent::Kind::Reclaimed ? 1 : 0;
			}
			return left() && reclaimed >= 2;
		}))
		{
			return left() ? "the client's objects were not reclaimed" : "the client's leave was not seen";
		}
		for (NetId id : clientIds)
		{
			if (rig.Rep.OwnerOf(id) != HOST_SLOT)
			{
				return "a client object was not reclaimed by the host";
			}
		}
		std::printf("net-check host: client left, %d objects reclaimed\n", reclaimed);
		return {};
	}

	std::string RepClientScenario(const std::string& address, uint16_t port)
	{
		RepRig rig;
		std::string error;
		std::unique_ptr<Transport> transport = UdpTransport::Connect(address, port, error);
		if (!transport)
		{
			return error;
		}
		rig.S.StartClient(std::move(transport), "Client");
		const Clock::time_point deadline = Clock::now() + REP_BUDGET;

		RepWorld world;
		bool synced = false;
		int initial = 0;
		int live = 0;
		int mine = 0;
		int despawned = 0;
		NetId mineId = NO_NET_ID;
		std::map<NetId, int> ownerChanged;
		const auto consume = [&]
		{
			for (const RepEvent& e : rig.TakeEvents())
			{
				switch (e.Type)
				{
				case RepEvent::Kind::Synced:
					synced = true;
					if (e.Initial != RepSettings() || e.Owner != rig.S.LocalSlot())
					{
						error = "the world settings or slot in Synced are wrong";
					}
					break;
				case RepEvent::Kind::SyncFailed:
					error = "the sync failed";
					break;
				case RepEvent::Kind::OwnershipDenied:
					error = "ownership was denied";
					break;
				case RepEvent::Kind::OwnerChanged:
					ownerChanged[e.Id] = e.Owner;
					break;
				case RepEvent::Kind::Spawned:
				{
					const uint16_t kind = e.ObjectKind;
					const bool isInitial = kind >= REP_FIRST_KIND && kind < REP_FIRST_KIND + REP_INITIAL_OBJECTS;
					const bool isLive = kind >= REP_LIVE_KIND && kind < REP_LIVE_KIND + REP_LIVE_SPAWNS;
					const int wantOwner = kind == REP_MINE_KIND ? rig.S.LocalSlot() : HOST_SLOT;
					if (!synced || (!isInitial && !isLive && kind != REP_MINE_KIND) || e.Owner != wantOwner || e.Initial != RepInitial(kind) || !world.Alive.emplace(e.Id, kind).second)
					{
						error = "a spawned object has the wrong kind, owner or initial bytes (kind " + std::to_string(kind) + ")";
						break;
					}
					initial += isInitial ? 1 : 0;
					live += isLive ? 1 : 0;
					mine += kind == REP_MINE_KIND ? 1 : 0;
					mineId = kind == REP_MINE_KIND ? e.Id : mineId;
					break;
				}
				case RepEvent::Kind::Despawned:
				{
					const auto it = world.Alive.find(e.Id);
					if (it == world.Alive.end() || it->second < REP_DESPAWN_FIRST || it->second >= REP_DESPAWN_FIRST + REP_DESPAWNS)
					{
						error = "an unexpected despawn";
						break;
					}
					world.Alive.erase(it);
					despawned++;
					break;
				}
				default:
					break;
				}
			}
		};

		if (!rig.Wait(deadline, [&]
		{
			consume();
			return !error.empty() || rig.Lost() || (initial == REP_INITIAL_OBJECTS && live == REP_LIVE_SPAWNS && mine == 1 && despawned == REP_DESPAWNS);
		}))
		{
			return "timed out waiting for the late join and the live spawns (" + std::to_string(initial) + " initial, " + std::to_string(live) + " live)";
		}
		if (!error.empty())
		{
			return error;
		}
		if (rig.Lost())
		{
			return "the host was lost";
		}
		std::printf("net-check client (%s): synced %d objects, %d live spawns, %d despawns\n", PLATFORM, initial, live, despawned);

		const NetId target = world.IdOfKind(REP_TARGET_KIND);
		rig.Rep.RequestOwnership(target);
		if (!rig.Wait(deadline, [&] { consume(); return !error.empty() || rig.Lost() || ownerChanged.contains(target); }) || !error.empty())
		{
			return error.empty() ? "no answer to the ownership request" : error;
		}
		const int local = rig.S.LocalSlot();
		if (ownerChanged[target] != local || !rig.Rep.Owns(target) || rig.Rep.OwnerOf(mineId) != local)
		{
			return "the ownership result is wrong";
		}

		const std::vector<NetId> sendIds = world.OwnedBy(rig, local);
		const std::vector<NetId> hostIds = world.OwnedBy(rig, HOST_SLOT, REP_HOST_TRACKED);
		if (sendIds.size() != 2 || hostIds.size() != REP_HOST_TRACKED)
		{
			return "unexpected ownership counts after the transfer";
		}
		RepTrackCheck check;
		check.SourceSlot = HOST_SLOT;
		check.Expected.insert(hostIds.begin(), hostIds.end());
		error = RepRunTracks(rig, sendIds, check, deadline);
		if (!error.empty())
		{
			return error;
		}
		check.Process(rig);
		std::printf("net-check client: tracks %d valid, %d bad of %d expected\n", check.Valid, check.Bad, check.Wanted());
		error = RepVerifyTracks(check);

		const std::array<uint8_t, 2> done{ REP_CONTROL_ID, REP_TRACKS_DONE };
		rig.S.Send(HOST_SLOT, done, Delivery::Reliable);
		rig.Wait(Clock::now() + std::chrono::milliseconds(100), [] { return false; });
		rig.S.Stop();
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		return error;
	}

	int RunRep(std::string_view endpoint, bool host)
	{
		std::string address;
		uint16_t port = 0;
		if (!SplitEndpoint(endpoint, address, port))
		{
			std::printf("net-check: expected --rep-%s=<ipv4>:<port>\n", host ? "host" : "client");
			return 2;
		}
		const std::string error = host ? RepHostScenario(address, port) : RepClientScenario(address, port);
		if (error.empty())
		{
			std::printf("NetCheck PASS\n");
			return 0;
		}
		std::printf("NetCheck FAIL: %s\n", error.c_str());
		return 1;
	}

}

int RunNetCheck(std::string_view argument)
{
	constexpr std::string_view LAN_HOST = "--lan-host";
	constexpr std::string_view LAN_BROWSE = "--lan-browse";
	const auto portAfter = [](std::string_view arg, std::string_view flag)
	{
		return arg.size() > flag.size() + 1 ? arg.substr(flag.size() + 1) : std::string_view();
	};
	if (argument.starts_with(LAN_HOST))
	{
		return RunLanHost(portAfter(argument, LAN_HOST));
	}
	if (argument.starts_with(LAN_BROWSE))
	{
		return RunLanBrowse(portAfter(argument, LAN_BROWSE));
	}

	constexpr std::string_view TCP_HOST = "--tcp-host=";
	constexpr std::string_view TCP_CLIENT = "--tcp-client=";
	constexpr std::string_view UDP_HOST = "--udp-host=";
	constexpr std::string_view UDP_CLIENT = "--udp-client=";
	constexpr std::string_view REP_HOST = "--rep-host=";
	constexpr std::string_view REP_CLIENT = "--rep-client=";
	if (argument.starts_with(TCP_HOST))
	{
		return RunHost(argument.substr(TCP_HOST.size()), false);
	}
	if (argument.starts_with(TCP_CLIENT))
	{
		return RunClient(argument.substr(TCP_CLIENT.size()), false);
	}
	if (argument.starts_with(UDP_HOST))
	{
		return RunHost(argument.substr(UDP_HOST.size()), true);
	}
	if (argument.starts_with(UDP_CLIENT))
	{
		return RunClient(argument.substr(UDP_CLIENT.size()), true);
	}
	if (argument.starts_with(REP_HOST))
	{
		return RunRep(argument.substr(REP_HOST.size()), true);
	}
	if (argument.starts_with(REP_CLIENT))
	{
		return RunRep(argument.substr(REP_CLIENT.size()), false);
	}
	return -1;
}
