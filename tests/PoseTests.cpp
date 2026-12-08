#include "TestFramework.h"
#include "TransportTestUtils.h"

#include <DingoNet/Bytes.h>
#include <DingoNet/Conditioner.h>
#include <DingoNet/LoopbackTransport.h>
#include <DingoNet/Mirror.h>
#include <DingoNet/Pose.h>
#include <DingoNet/Replication.h>
#include <DingoNet/Session.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <vector>

using namespace Dingo::Net;
using TransportTest::Endpoint;

namespace
{

	using Pose12 = Pose<12>;
	using PoseTracks = Tracks<int, Pose12>;

	static_assert(PoseTracks::Extrapolates);
	static_assert(POSE_BYTES<12> == 49);

	Quat AxisAngle(double ax, double ay, double az, double angle)
	{
		const double length = std::sqrt(ax * ax + ay * ay + az * az);
		const double s = std::sin(angle * 0.5) / length;
		return { static_cast<float>(ax * s), static_cast<float>(ay * s), static_cast<float>(az * s), static_cast<float>(std::cos(angle * 0.5)) };
	}

	double AngleBetweenDegrees(const Quat& a, const Quat& b)
	{
		const double w = static_cast<double>(a.W) * b.W + static_cast<double>(a.X) * b.X + static_cast<double>(a.Y) * b.Y + static_cast<double>(a.Z) * b.Z;
		const double x = static_cast<double>(a.W) * -b.X + static_cast<double>(a.X) * b.W + static_cast<double>(a.Y) * -b.Z - static_cast<double>(a.Z) * -b.Y;
		const double y = static_cast<double>(a.W) * -b.Y - static_cast<double>(a.X) * -b.Z + static_cast<double>(a.Y) * b.W + static_cast<double>(a.Z) * -b.X;
		const double z = static_cast<double>(a.W) * -b.Z + static_cast<double>(a.X) * -b.Y - static_cast<double>(a.Y) * -b.X + static_cast<double>(a.Z) * b.W;
		return 2.0 * std::atan2(std::sqrt(x * x + y * y + z * z), std::fabs(w)) * 180.0 / 3.14159265358979323846;
	}

	double Length(const Quat& q)
	{
		return std::sqrt(static_cast<double>(q.X) * q.X + static_cast<double>(q.Y) * q.Y + static_cast<double>(q.Z) * q.Z + static_cast<double>(q.W) * q.W);
	}

	double MaxJointErrorDegrees(const Pose12& a, const Pose12& b)
	{
		double worst = AngleBetweenDegrees(a.HipRotation, b.HipRotation);
		for (size_t i = 0; i < a.BoneRotations.size(); i++)
		{
			worst = (std::max)(worst, AngleBetweenDegrees(a.BoneRotations[i], b.BoneRotations[i]));
		}
		return worst;
	}

	double HipDistance(const Pose12& a, const Pose12& b)
	{
		const double dx = static_cast<double>(a.Hip.X) - b.Hip.X;
		const double dy = static_cast<double>(a.Hip.Y) - b.Hip.Y;
		const double dz = static_cast<double>(a.Hip.Z) - b.Hip.Z;
		return std::sqrt(dx * dx + dy * dy + dz * dz);
	}

	Pose12 Truth(double time)
	{
		Pose12 pose;
		pose.Hip = { static_cast<float>(4.0 * std::sin(0.7 * time)), static_cast<float>(1.0 + 0.3 * std::cos(1.3 * time)), static_cast<float>(2.0 * time) };
		pose.HipRotation = AxisAngle(0.0, 1.0, 0.2, 0.8 * time);
		for (size_t i = 0; i < pose.BoneRotations.size(); i++)
		{
			const double k = static_cast<double>(i);
			pose.BoneRotations[i] = AxisAngle(std::sin(k + 1.0), std::cos(2.0 * k + 1.0), 0.5 + 0.1 * k, (1.0 + 0.3 * k) * time + k);
		}
		return pose;
	}

	std::vector<uint8_t> Encode(const Pose12& pose)
	{
		ByteWriter w;
		WritePose(w, pose);
		return w.Data();
	}

	Pose12 Decode(const std::vector<uint8_t>& bytes)
	{
		ByteReader r(bytes);
		Pose12 pose;
		CHECK(ReadPose(r, pose));
		return pose;
	}

	struct FakeClock
	{
		std::chrono::steady_clock::time_point Now{};

		void Set(double seconds)
		{
			Now = std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(seconds)));
		}
	};

	class PoseTap final : public TransportDecorator
	{
	public:
		using TransportDecorator::TransportDecorator;

		void Send(PeerId to, std::span<const uint8_t> data, Delivery delivery) override
		{
			if (IsUnreliable(delivery) && data.size() > 30)
			{
				Sent[to].push_back(data.size());
			}
			TransportDecorator::Send(to, data, delivery);
		}

		std::map<PeerId, std::vector<size_t>> Sent;
	};

	struct PoseNode
	{
		PoseNode(SessionParams params, const ReplicationParams& rp) : S(std::move(params)), Rep(S, rp)
		{
			S.SetRouter(&Router);
			Rep.Register(Router);
		}

		void Update()
		{
			S.Update();
			S.TakeEvents();
			for (Session::Message& m : S.TakeMessages())
			{
				Router.Dispatch(m.Slot, m.Data, S.IsHost());
			}
			Rep.Update();
			Rep.TakeTracks();
		}

		MessageRouter Router;
		Session S;
		Replicator Rep;
		PoseTap* Tap = nullptr;
	};

	struct PoseRig
	{
		static constexpr uint16_t PROTOCOL = 31;
		static constexpr uint32_t CONTENT = 0x0BADF00D;

		explicit PoseRig(int clients)
		{
			Host = std::make_unique<PoseNode>(Params(), Rp);
			std::unique_ptr<LoopbackTransport> listen = LoopbackTransport::Listen();
			LoopbackTransport* link = listen.get();
			auto hostTap = std::make_unique<PoseTap>(std::move(listen));
			Host->Tap = hostTap.get();
			Host->S.StartHost(std::move(hostTap), "Host");
			for (int i = 0; i < clients; i++)
			{
				Nodes.push_back(std::make_unique<PoseNode>(Params(), Rp));
				PoseNode& node = *Nodes.back();
				auto tap = std::make_unique<PoseTap>(LoopbackTransport::Connect(*link));
				node.Tap = tap.get();
				node.S.StartClient(std::move(tap), std::string(1, static_cast<char>('A' + i)));
			}
			Run(30);
		}

		SessionParams Params()
		{
			SessionParams params;
			params.MaxSlots = 4;
			params.Protocol = PROTOCOL;
			params.ContentHash = WithReplication(CONTENT, Rp);
			params.Epochs = true;
			params.Clock = [this] { return Time.Now; };
			return params;
		}

		void Step(int ms)
		{
			Time.Now += std::chrono::milliseconds(ms);
			for (std::unique_ptr<PoseNode>& node : Nodes)
			{
				node->Update();
			}
			Host->Update();
		}

		void Run(int steps)
		{
			for (int i = 0; i < steps; i++)
			{
				Step(10);
			}
		}

		void ClearTaps()
		{
			Host->Tap->Sent.clear();
			for (std::unique_ptr<PoseNode>& node : Nodes)
			{
				node->Tap->Sent.clear();
			}
		}

		FakeClock Time;
		ReplicationParams Rp;
		std::unique_ptr<PoseNode> Host;
		std::vector<std::unique_ptr<PoseNode>> Nodes;
	};

}

TEST(PoseWritesGoldenBytes)
{
	Pose12 pose;
	pose.Hip = { 1.5f, -1.5f, 0.25f };
	pose.BoneRotations[1] = { 0.190813f, 0.0f, -0.258146f, 0.947076f };
	pose.BoneRotations[2] = { 0.0f, 0.0f, -1.0f, 0.0f };

	ByteWriter w;
	WritePose(w, pose);
	CHECK(w.Size() == POSE_BYTES<12>);

	std::vector<uint8_t> expected = {
		0x96, 0x00, 0x00,
		0x6A, 0xFF, 0xFF,
		0x19, 0x00, 0x00,
		0xFF, 0xFD, 0xF7, 0xDF,
		0x7E, 0xBF, 0xDF,
		0x50, 0x3F, 0xE8,
		0x7E, 0xBF, 0x9F };
	for (int i = 3; i < 12; i++)
	{
		expected.insert(expected.end(), { 0x7E, 0xBF, 0xDF });
	}
	CHECK(w.Data() == expected);

	const Pose12 decoded = Decode(w.Data());
	CHECK(std::fabs(decoded.Hip.X - 1.5f) < 1e-6f);
	CHECK(std::fabs(decoded.Hip.Y + 1.5f) < 1e-6f);
	CHECK(std::fabs(decoded.Hip.Z - 0.25f) < 1e-6f);
	CHECK(decoded.HipRotation.W == 1.0f);
	CHECK(AngleBetweenDegrees(decoded.BoneRotations[1], pose.BoneRotations[1]) < 0.01);
}

TEST(PoseReadFailsOnAShortRead)
{
	const std::vector<uint8_t> bytes = Encode(Truth(1.0));
	CHECK(bytes.size() == 49);
	const std::vector<uint8_t> shortBytes(bytes.begin(), bytes.begin() + 48);
	ByteReader r(shortBytes);
	Pose12 pose;
	CHECK(!ReadPose(r, pose));
}

TEST(PoseInterpolateHitsTheEndsAndStaysUnit)
{
	const Pose12 a = Decode(Encode(Truth(0.0)));
	const Pose12 b = Decode(Encode(Truth(0.5)));
	const Pose12 atA = Interpolate(a, b, 0.0);
	const Pose12 atB = Interpolate(a, b, 1.0);
	CHECK(HipDistance(atA, a) < 1e-5);
	CHECK(HipDistance(atB, b) < 1e-5);
	CHECK(MaxJointErrorDegrees(atA, a) < 0.01);
	CHECK(MaxJointErrorDegrees(atB, b) < 0.01);

	for (double t : { 0.1, 0.25, 0.5, 0.9 })
	{
		const Pose12 mid = Interpolate(a, b, t);
		CHECK(std::fabs(Length(mid.HipRotation) - 1.0) < 1e-6);
		for (const Quat& bone : mid.BoneRotations)
		{
			CHECK(std::fabs(Length(bone) - 1.0) < 1e-6);
		}
	}

	const Pose12 half = Interpolate(a, b, 0.5);
	CHECK(std::fabs(half.Hip.X - (a.Hip.X + b.Hip.X) * 0.5f) < 1e-5f);
}

TEST(PoseInterpolateTakesTheShortestArcAcrossAHemisphereFlip)
{
	Pose12 a;
	Pose12 b;
	b.HipRotation = AxisAngle(0.0, 1.0, 0.0, 1.0);
	Pose12 flipped = b;
	flipped.HipRotation = { -b.HipRotation.X, -b.HipRotation.Y, -b.HipRotation.Z, -b.HipRotation.W };

	const Pose12 viaPositive = Interpolate(a, b, 0.5);
	const Pose12 viaNegative = Interpolate(a, flipped, 0.5);
	CHECK(AngleBetweenDegrees(viaPositive.HipRotation, viaNegative.HipRotation) < 1e-4);
	CHECK(AngleBetweenDegrees(viaPositive.HipRotation, AxisAngle(0.0, 1.0, 0.0, 0.5)) < 1e-4);
	CHECK(std::fabs(Length(viaNegative.HipRotation) - 1.0) < 1e-6);

	const Pose12 same = Interpolate(b, b, 0.37);
	CHECK(AngleBetweenDegrees(same.HipRotation, b.HipRotation) < 1e-4);
}

TEST(PoseExtrapolateMovesOnlyTheHip)
{
	const Pose12 a = Truth(0.0);
	const Pose12 b = Truth(1.0);
	const Pose12 out = Extrapolate(a, b, 1.5);
	CHECK(std::fabs(out.Hip.X - (a.Hip.X + (b.Hip.X - a.Hip.X) * 1.5f)) < 1e-4f);
	CHECK(std::fabs(out.Hip.Z - (a.Hip.Z + (b.Hip.Z - a.Hip.Z) * 1.5f)) < 1e-4f);
	CHECK(MaxJointErrorDegrees(out, b) == 0.0);
}

TEST(PoseTracksExtrapolateStopsAtMaxExtrapolate)
{
	PoseTracks tracks;
	Pose12 a;
	Pose12 b;
	b.Hip = { 10.0f, 0.0f, 0.0f };
	b.HipRotation = AxisAngle(0.0, 1.0, 0.0, 1.0);
	tracks.Push(1, 1.0, a);
	tracks.Push(1, 2.0, b);

	CHECK(std::fabs(tracks.Sample(1, 2.1)->Hip.X - 11.0f) < 1e-4f);
	CHECK(std::fabs(tracks.Sample(1, 2.15)->Hip.X - 11.5f) < 1e-4f);
	CHECK(std::fabs(tracks.Sample(1, 5.0)->Hip.X - 11.5f) < 1e-4f);
	CHECK(AngleBetweenDegrees(tracks.Sample(1, 2.1)->HipRotation, b.HipRotation) == 0.0);
	CHECK(std::fabs(tracks.Sample(1, 1.5)->Hip.X - 5.0f) < 1e-4f);
}

TEST(PoseRagdollFeedOverLaggyLinkStaysWithinBounds)
{
	FakeClock clock;
	LoopbackPair pair = CreateLoopbackPair();
	ConditionerParams params;
	params.LagSeconds = 0.1;
	params.JitterSeconds = 0.03;
	params.Loss = 0.1f;
	params.Clock = [&clock] { return clock.Now; };
	Conditioner sender(std::move(pair.Client), params);
	Endpoint host{ pair.Host.get() };
	Endpoint client{ &sender };
	host.Poll();
	client.Poll();
	const auto connected = client.Find(PeerEvent::Kind::Connected);
	CHECK(connected != nullptr);
	if (connected == nullptr)
	{
		return;
	}
	const PeerId toHost = connected->Peer;

	RenderClock renderClock;
	PoseTracks tracks;
	constexpr double FRAME = 1.0 / 60.0;
	constexpr double SEND_STEP = 0.05;
	constexpr int FRAMES = 60 * 40;
	constexpr int WARM_UP_FRAMES = 60 * 2;

	double nextSend = 0.0;
	double previousRender = -1e300;
	double worstHip = 0.0;
	double worstJoint = 0.0;
	double worstInterpolated = 0.0;
	double newestStamp = -1.0;
	bool renderWentBack = false;
	int measured = 0;
	int interpolated = 0;

	for (int frame = 0; frame < FRAMES; frame++)
	{
		const double now = frame * FRAME;
		clock.Set(now);

		while (nextSend <= now)
		{
			ByteWriter w;
			w.U32(static_cast<uint32_t>(std::lround(nextSend * 1000.0)));
			WritePose(w, Truth(nextSend));
			sender.Send(toHost, w.Data(), Delivery::Unreliable);
			nextSend += SEND_STEP;
		}

		client.Poll();
		host.Poll();
		for (const Packet& packet : host.Packets)
		{
			ByteReader r(packet.Data);
			const double stamp = r.U32() / 1000.0;
			Pose12 pose;
			if (ReadPose(r, pose))
			{
				newestStamp = (std::max)(newestStamp, stamp);
				renderClock.OnSnapshot(stamp);
				tracks.Push(0, stamp, pose);
			}
		}
		host.Packets.clear();

		renderClock.Advance(FRAME);
		if (!renderClock.HasTime())
		{
			continue;
		}
		const double renderTime = renderClock.RenderTime();
		if (renderTime < previousRender)
		{
			renderWentBack = true;
		}
		previousRender = renderTime;

		if (frame < WARM_UP_FRAMES)
		{
			continue;
		}
		const auto sampled = tracks.Sample(0, renderTime);
		CHECK(sampled.has_value());
		if (!sampled.has_value())
		{
			return;
		}
		const Pose12 truth = Truth(renderTime);
		worstHip = (std::max)(worstHip, HipDistance(*sampled, truth));
		const double joint = MaxJointErrorDegrees(*sampled, truth);
		worstJoint = (std::max)(worstJoint, joint);
		if (renderTime <= newestStamp)
		{
			worstInterpolated = (std::max)(worstInterpolated, joint);
			interpolated++;
		}
		measured++;
	}

	CHECK(measured > 60 * 30);
	CHECK(!renderWentBack);
	CHECK(worstHip <= 0.026);
	CHECK(worstJoint <= 31.0);
	CHECK(interpolated > 60 * 10);
	CHECK(worstInterpolated <= 1.75);
}

TEST(PoseBudgetFourPlayersAtTwentyHertzStaysUnderSixKilobytesPerSecond)
{
	constexpr int ROUNDS = 40;
	constexpr size_t HEADER_ESTIMATE = 40;
	PoseRig rig(3);
	std::vector<NetId> ids;
	ids.push_back(rig.Host->Rep.Spawn(1, HOST_SLOT));
	for (int i = 0; i < 3; i++)
	{
		ids.push_back(rig.Host->Rep.Spawn(1, rig.Nodes[i]->S.LocalSlot()));
	}
	rig.Run(50);

	std::vector<PoseNode*> nodes = { rig.Host.get() };
	for (std::unique_ptr<PoseNode>& node : rig.Nodes)
	{
		nodes.push_back(node.get());
	}

	for (int round = 0; round < 10 + ROUNDS; round++)
	{
		if (round == 10)
		{
			rig.ClearTaps();
		}
		for (size_t i = 0; i < nodes.size(); i++)
		{
			const std::vector<uint8_t> bytes = Encode(Truth(round * 0.05 + static_cast<double>(i)));
			const std::vector<std::pair<NetId, std::span<const uint8_t>>> entries{ { ids[i], bytes } };
			nodes[i]->Rep.SendTracks(nodes[i]->S.Now(), entries);
		}
		for (int step = 0; step < 5; step++)
		{
			rig.Step(10);
		}
	}

	for (const auto& [peer, sizes] : rig.Host->Tap->Sent)
	{
		size_t payload = 0;
		for (const size_t size : sizes)
		{
			payload += size;
		}
		CHECK(sizes.size() == ROUNDS);
		CHECK(payload == ROUNDS * size_t(178));
		const size_t perSecond = 20 * (payload / ROUNDS + HEADER_ESTIMATE * sizes.size() / ROUNDS);
		CHECK(perSecond < 6000);
	}
	CHECK(rig.Host->Tap->Sent.size() == 3);

	for (const std::unique_ptr<PoseNode>& node : rig.Nodes)
	{
		for (const auto& [peer, sizes] : node->Tap->Sent)
		{
			size_t payload = 0;
			for (const size_t size : sizes)
			{
				payload += size;
			}
			CHECK(sizes.size() == ROUNDS);
			CHECK(payload == ROUNDS * size_t(62));
			CHECK(20 * (payload / ROUNDS + HEADER_ESTIMATE) < 6000);
		}
	}
}

TEST(PoseBatchOfFourEntriesFitsOnePacketWithEpochsOn)
{
	PoseRig rig(1);
	PoseNode& client = *rig.Nodes[0];
	const int slot = client.S.LocalSlot();
	std::vector<NetId> ids;
	for (int i = 0; i < 4; i++)
	{
		ids.push_back(rig.Host->Rep.Spawn(1, slot));
	}
	rig.Run(50);
	rig.ClearTaps();

	std::vector<std::vector<uint8_t>> bytes;
	std::vector<std::pair<NetId, std::span<const uint8_t>>> entries;
	for (int i = 0; i < 4; i++)
	{
		bytes.push_back(Encode(Truth(static_cast<double>(i))));
	}
	for (int i = 0; i < 4; i++)
	{
		entries.emplace_back(ids[i], bytes[i]);
	}
	client.Rep.SendTracks(client.S.Now(), entries);
	rig.Run(10);

	CHECK(client.S.MaxUnreliablePayload() == MAX_UNRELIABLE_BYTES - EPOCH_STAMP_BYTES);
	CHECK(client.Tap->Sent.size() == 1);
	const std::vector<size_t>& sizes = client.Tap->Sent.begin()->second;
	CHECK(sizes.size() == 1);
	CHECK(sizes[0] - EPOCH_STAMP_BYTES <= client.S.MaxUnreliablePayload());
	CHECK(sizes[0] == 1 + EPOCH_STAMP_BYTES + 1 + 5 + 4 * (4 + 49));
}
