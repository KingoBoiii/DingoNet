#include "TestFramework.h"

#include <DingoNet/Bytes.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace Dingo::Net;

namespace
{

	bool Near(float a, float b, float tolerance)
	{
		return std::fabs(a - b) <= tolerance;
	}

	float AngleDistance(float a, float b)
	{
		const float d = std::fmod(std::fabs(a - b), 360.0f);
		return (std::min)(d, 360.0f - d);
	}

	double AngleBetweenDegrees(const Quat& a, const Quat& b)
	{
		const double w = static_cast<double>(a.W) * b.W + static_cast<double>(a.X) * b.X + static_cast<double>(a.Y) * b.Y + static_cast<double>(a.Z) * b.Z;
		const double x = static_cast<double>(a.W) * -b.X + static_cast<double>(a.X) * b.W + static_cast<double>(a.Y) * -b.Z - static_cast<double>(a.Z) * -b.Y;
		const double y = static_cast<double>(a.W) * -b.Y - static_cast<double>(a.X) * -b.Z + static_cast<double>(a.Y) * b.W + static_cast<double>(a.Z) * -b.X;
		const double z = static_cast<double>(a.W) * -b.Z + static_cast<double>(a.X) * -b.Y - static_cast<double>(a.Y) * -b.X + static_cast<double>(a.Z) * b.W;
		return 2.0 * std::atan2(std::sqrt(x * x + y * y + z * z), std::fabs(w)) * 180.0 / 3.14159265358979323846;
	}

	Quat Normalized(double x, double y, double z, double w)
	{
		const double norm = std::sqrt(x * x + y * y + z * z + w * w);
		return { static_cast<float>(x / norm), static_cast<float>(y / norm), static_cast<float>(z / norm), static_cast<float>(w / norm) };
	}

	std::vector<Quat> RandomQuats(size_t count)
	{
		std::mt19937 rng(12345);
		const auto unit = [&rng] { return (static_cast<double>(rng()) + 1.0) / 4294967297.0; };
		const auto gaussians = [&unit](double& a, double& b)
		{
			const double radius = std::sqrt(-2.0 * std::log(unit()));
			const double angle = 6.283185307179586 * unit();
			a = radius * std::cos(angle);
			b = radius * std::sin(angle);
		};
		std::vector<Quat> quats;
		quats.reserve(count);
		for (size_t i = 0; i < count; i++)
		{
			double x, y, z, w;
			gaussians(x, y);
			gaussians(z, w);
			quats.push_back(Normalized(x, y, z, w));
		}
		return quats;
	}

	bool IsIdentity(const Quat& q)
	{
		return q.X == 0.0f && q.Y == 0.0f && q.Z == 0.0f && q.W == 1.0f;
	}

	uint32_t Bits(float value)
	{
		uint32_t bits;
		std::memcpy(&bits, &value, sizeof(bits));
		return bits;
	}

}

TEST(BytesIntegersRoundTripAtTheirEdges)
{
	ByteWriter w;
	w.U8(0);
	w.U8(255);
	w.U16(0);
	w.U16(0xFFFF);
	w.U32(0);
	w.U32(0xFFFFFFFFu);
	w.U64(0);
	w.U64((std::numeric_limits<uint64_t>::max)());
	w.I16(-32768);
	w.I16(32767);
	w.I16(-1);
	CHECK(w.Size() == 2 + 4 + 8 + 16 + 6);

	ByteReader r(w.Data());
	CHECK(r.U8() == 0);
	CHECK(r.U8() == 255);
	CHECK(r.U16() == 0);
	CHECK(r.U16() == 0xFFFF);
	CHECK(r.U32() == 0);
	CHECK(r.U32() == 0xFFFFFFFFu);
	CHECK(r.U64() == 0);
	CHECK(r.U64() == (std::numeric_limits<uint64_t>::max)());
	CHECK(r.I16() == -32768);
	CHECK(r.I16() == 32767);
	CHECK(r.I16() == -1);
	CHECK(r.Ok());
	CHECK(r.Remaining() == 0);
}

TEST(BytesWireLayoutIsLittleEndianAndStable)
{
	ByteWriter w;
	w.U32(0x04030201u);
	w.U64(0x0807060504030201ull);
	w.F32(1.0f);
	w.Str("ab");
	w.Coord(1.5f);
	w.Angle16(180.0f);
	w.Angle8(90.0f);
	w.Unit8(1.0f);

	const std::vector<uint8_t> expected = {
		0x01, 0x02, 0x03, 0x04,
		0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
		0x00, 0x00, 0x80, 0x3F,
		0x02, 'a', 'b',
		0x96, 0x00,
		0x00, 0x80,
		0x40,
		0xFF
	};
	CHECK(w.Data() == expected);
}

TEST(BytesFloatsKeepTheirExactBits)
{
	const float values[] = {
		0.0f, -0.0f, 1.5f, -123456.789f,
		(std::numeric_limits<float>::min)(),
		(std::numeric_limits<float>::denorm_min)(),
		(std::numeric_limits<float>::max)(),
		std::numeric_limits<float>::infinity(),
		-std::numeric_limits<float>::infinity(),
		std::numeric_limits<float>::quiet_NaN()
	};

	ByteWriter w;
	for (float value : values)
	{
		w.F32(value);
	}

	ByteReader r(w.Data());
	for (float value : values)
	{
		CHECK(Bits(r.F32()) == Bits(value));
	}
	CHECK(r.Ok());
}

TEST(BytesStringsRoundTripAndCapAt255Bytes)
{
	const std::string longText(300, 'x');

	ByteWriter w;
	w.Str("");
	w.Str("hello");
	w.Str(longText);
	CHECK(w.Size() == 1 + 6 + 256);

	ByteReader r(w.Data());
	CHECK(r.Str().empty());
	CHECK(r.Str() == "hello");
	CHECK(r.Str() == std::string(255, 'x'));
	CHECK(r.Ok());
}

TEST(BytesCoordQuantizesToCentimetresAndClamps)
{
	const float inRange[] = { 0.0f, 1.234f, -1.234f, 100.0f, -250.75f, 327.67f, -327.68f };
	const float nan = std::numeric_limits<float>::quiet_NaN();
	const float inf = std::numeric_limits<float>::infinity();

	ByteWriter w;
	for (float value : inRange)
	{
		w.Coord(value);
	}
	w.Coord(1000.0f);
	w.Coord(-1000.0f);
	w.Coord(inf);
	w.Coord(-inf);
	w.Coord(nan);

	ByteReader r(w.Data());
	for (float value : inRange)
	{
		CHECK(Near(r.Coord(), value, 0.005f));
	}
	CHECK(Near(r.Coord(), 327.67f, 1e-4f));
	CHECK(Near(r.Coord(), -327.68f, 1e-4f));
	CHECK(Near(r.Coord(), 327.67f, 1e-4f));
	CHECK(Near(r.Coord(), -327.68f, 1e-4f));
	CHECK(r.Coord() == 0.0f);
	CHECK(r.Ok());
}

TEST(BytesAnglesWrapAndQuantize)
{
	const float angles[] = { 0.0f, 45.0f, 90.0f, 180.0f, 270.0f, 359.0f, -90.0f, 720.0f, -725.0f, 359.999f };
	const float nan = std::numeric_limits<float>::quiet_NaN();
	const float inf = std::numeric_limits<float>::infinity();

	ByteWriter w;
	for (float angle : angles)
	{
		w.Angle16(angle);
		w.Angle8(angle);
	}
	w.Angle16(nan);
	w.Angle8(inf);

	ByteReader r(w.Data());
	for (float angle : angles)
	{
		const float a16 = r.Angle16();
		const float a8 = r.Angle8();
		CHECK(a16 >= 0.0f && a16 < 360.0f);
		CHECK(a8 >= 0.0f && a8 < 360.0f);
		CHECK(AngleDistance(a16, angle) <= 360.0f / 65536.0f);
		CHECK(AngleDistance(a8, angle) <= 360.0f / 256.0f);
	}
	CHECK(r.Angle16() == 0.0f);
	CHECK(r.Angle8() == 0.0f);
	CHECK(r.Ok());
}

TEST(BytesUnit8ClampsToZeroOne)
{
	ByteWriter w;
	w.Unit8(0.0f);
	w.Unit8(1.0f);
	w.Unit8(0.5f);
	w.Unit8(-1.0f);
	w.Unit8(2.0f);
	w.Unit8(std::numeric_limits<float>::quiet_NaN());

	ByteReader r(w.Data());
	CHECK(r.Unit8() == 0.0f);
	CHECK(r.Unit8() == 1.0f);
	CHECK(Near(r.Unit8(), 0.5f, 1.0f / 255.0f));
	CHECK(r.Unit8() == 0.0f);
	CHECK(r.Unit8() == 1.0f);
	CHECK(r.Unit8() == 0.0f);
	CHECK(r.Ok());
}

TEST(BytesTruncatedReadsReturnZeroAndStayFailed)
{
	const std::vector<uint8_t> three = { 0x11, 0x22, 0x33 };

	ByteReader r32(three);
	CHECK(r32.U32() == 0);
	CHECK(!r32.Ok());
	CHECK(r32.Remaining() == 3);
	CHECK(r32.U8() == 0);
	CHECK(!r32.Ok());

	const std::vector<uint8_t> seven(7, 0xAB);
	ByteReader r64(seven);
	CHECK(r64.U64() == 0);
	CHECK(!r64.Ok());

	ByteReader rf(three);
	CHECK(Bits(rf.F32()) == 0);
	CHECK(!rf.Ok());

	const std::vector<uint8_t> shortString = { 10, 'a', 'b', 'c' };
	ByteReader rs(shortString);
	CHECK(rs.Str().empty());
	CHECK(!rs.Ok());

	ByteReader empty(nullptr, 0);
	CHECK(empty.U8() == 0);
	CHECK(empty.Coord() == 0.0f);
	CHECK(!empty.Ok());

	const std::vector<uint8_t> one(1, 0x7F);
	ByteReader r16(one);
	CHECK(r16.U16() == 0);
	CHECK(!r16.Ok());

	const std::vector<uint8_t> exactString = { 3, 'a', 'b', 'c' };
	ByteReader exact(exactString);
	CHECK(exact.Str() == "abc");
	CHECK(exact.Ok());
	CHECK(exact.Remaining() == 0);
}

TEST(BytesQuantizerBoundariesMatchHeadstoneBytes)
{
	const float nan = std::numeric_limits<float>::quiet_NaN();
	const float inf = std::numeric_limits<float>::infinity();

	ByteWriter w;
	w.Coord(0.125f);
	w.Coord(-0.125f);
	w.Coord(1000.0f);
	w.Coord(-1000.0f);
	w.Coord(-0.0f);
	w.Angle16(-1e-6f);
	w.Angle16(359.9999f);
	w.Angle16(359.997f);
	w.Angle8(358.6f);
	w.Angle8(359.3f);
	w.Angle8(nan);
	w.Unit8(0.5f);
	w.Unit8(inf);
	w.Unit8(-inf);

	const std::vector<uint8_t> expected = {
		0x0D, 0x00,
		0xF3, 0xFF,
		0xFF, 0x7F,
		0x00, 0x80,
		0x00, 0x00,
		0x00, 0x00,
		0x00, 0x00,
		0xFF, 0xFF,
		0xFF,
		0x00,
		0x00,
		0x80,
		0xFF,
		0x00
	};
	CHECK(w.Data() == expected);
}

TEST(BytesPeekAndClear)
{
	const std::vector<uint8_t> packet = { 7, 1, 2 };
	CHECK(PeekU8(packet) == 7);
	CHECK(PeekU8({}) == 0);

	ByteWriter w;
	w.U32(42);
	w.Clear();
	CHECK(w.Size() == 0);
	w.U8(9);
	CHECK(w.Data() == std::vector<uint8_t>(1, 9));

	const uint8_t raw[] = { 5, 6 };
	ByteReader r{ std::span<const uint8_t>(raw) };
	CHECK(r.U8() == 5);
	CHECK(r.Remaining() == 1);
	CHECK(r.Ok());
}

TEST(BytesQuat32StaysWithinPointOneFiveDegrees)
{
	double worst = 0.0;
	for (const Quat& q : RandomQuats(100000))
	{
		ByteWriter w;
		w.Quat32(q);
		CHECK(w.Size() == 4);
		ByteReader r(w.Data());
		const Quat decoded = r.Quat32();
		worst = (std::max)(worst, AngleBetweenDegrees(q, decoded));
	}
	CHECK(worst <= 0.15);
}

TEST(BytesQuat24StaysWithinOnePointTwoDegrees)
{
	double worst = 0.0;
	for (const Quat& q : RandomQuats(100000))
	{
		ByteWriter w;
		w.Quat24(q);
		CHECK(w.Size() == 3);
		ByteReader r(w.Data());
		const Quat decoded = r.Quat24();
		worst = (std::max)(worst, AngleBetweenDegrees(q, decoded));
	}
	CHECK(worst <= 1.2);
}

TEST(BytesQuatNegatedEncodesAlikeAndNonUnitIsNormalised)
{
	for (const Quat& q : RandomQuats(2000))
	{
		const Quat negated{ -q.X, -q.Y, -q.Z, -q.W };
		const Quat scaled{ q.X * 4.0f, q.Y * 4.0f, q.Z * 4.0f, q.W * 4.0f };
		ByteWriter a;
		ByteWriter b;
		ByteWriter c;
		a.Quat32(q);
		a.Quat24(q);
		b.Quat32(negated);
		b.Quat24(negated);
		c.Quat32(scaled);
		c.Quat24(scaled);
		CHECK(a.Data() == b.Data());
		ByteReader reader(c.Data());
		ByteReader expected(a.Data());
		CHECK(AngleBetweenDegrees(reader.Quat32(), expected.Quat32()) < 0.01);
		CHECK(AngleBetweenDegrees(reader.Quat24(), expected.Quat24()) < 0.01);
	}
}

TEST(BytesQuatDegenerateInputsDecodeToIdentity)
{
	const float nan = std::numeric_limits<float>::quiet_NaN();
	const float inf = std::numeric_limits<float>::infinity();
	const Quat inputs[] = { { nan, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 0.0f, nan }, { inf, 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f, 1.0f } };
	for (const Quat& q : inputs)
	{
		ByteWriter w;
		w.Quat32(q);
		w.Quat24(q);
		ByteReader r(w.Data());
		CHECK(IsIdentity(r.Quat32()));
		CHECK(IsIdentity(r.Quat24()));
		CHECK(r.Ok());
	}
}

TEST(BytesQuatGoldenBytes)
{
	const Quat on32{ 0.980428f, 0.123156f, 0.0f, -0.153598f };
	const Quat on24{ 0.190813f, 0.0f, -0.258146f, 0.947076f };
	ByteWriter w;
	w.Quat32({ 0.0f, 0.0f, 0.0f, 1.0f });
	w.Quat32(on32);
	w.Quat32({ -on32.X, -on32.Y, -on32.Z, -on32.W });
	w.Quat24({ 0.0f, 0.0f, 0.0f, 1.0f });
	w.Quat24(on24);
	w.Quat24({ 0.0f, 0.0f, -1.0f, 0.0f });
	const std::vector<uint8_t> expected = {
		0xFF, 0xFD, 0xF7, 0xDF,
		0x90, 0xFD, 0x87, 0x25,
		0x90, 0xFD, 0x87, 0x25,
		0x7E, 0xBF, 0xDF,
		0x50, 0x3F, 0xE8,
		0x7E, 0xBF, 0x9F };
	CHECK(w.Data() == expected);
}

TEST(BytesQuat24IgnoresItsSpareBitAndClampsMalformedCodes)
{
	const std::vector<uint8_t> spare = { 0x7F, 0xBF, 0xDF };
	ByteReader a(spare);
	CHECK(IsIdentity(a.Quat24()));

	const std::vector<uint8_t> malformed = { 0xFE, 0xFF, 0xFF };
	ByteReader b(malformed);
	const Quat q = b.Quat24();
	CHECK(std::isfinite(q.X) && std::isfinite(q.Y) && std::isfinite(q.Z) && std::isfinite(q.W));
	CHECK(Near(q.X * q.X + q.Y * q.Y + q.Z * q.Z + q.W * q.W, 1.0f, 1e-5f));
}

TEST(BytesQuatShortReadFails)
{
	const std::vector<uint8_t> shortData = { 1, 2 };
	ByteReader r(shortData);
	r.Quat24();
	CHECK(!r.Ok());
	ByteReader r32(shortData);
	r32.Quat32();
	CHECK(!r32.Ok());
}

TEST(BytesCoord24RoundTripsWithinHalfACentimetre)
{
	std::mt19937 rng(777);
	ByteWriter w;
	std::vector<float> values;
	for (int i = 0; i < 10000; i++)
	{
		values.push_back(static_cast<float>(static_cast<double>(rng()) / 4294967295.0 * 2000.0 - 1000.0));
		w.Coord24(values.back());
	}
	CHECK(w.Size() == 30000);
	ByteReader r(w.Data());
	for (const float value : values)
	{
		CHECK(Near(r.Coord24(), value, 0.005f + 1e-4f));
	}
	CHECK(r.Ok());
}

TEST(BytesCoord24ClampsNanAndGoldenBytes)
{
	const float nan = std::numeric_limits<float>::quiet_NaN();
	ByteWriter w;
	w.Coord24(1.5f);
	w.Coord24(-1.5f);
	w.Coord24(0.25f);
	w.Coord24(1e6f);
	w.Coord24(-1e6f);
	w.Coord24(nan);
	w.Coord24(std::numeric_limits<float>::infinity());
	const std::vector<uint8_t> expected = {
		0x96, 0x00, 0x00,
		0x6A, 0xFF, 0xFF,
		0x19, 0x00, 0x00,
		0xFF, 0xFF, 0x7F,
		0x00, 0x00, 0x80,
		0x00, 0x00, 0x00,
		0xFF, 0xFF, 0x7F };
	CHECK(w.Data() == expected);

	ByteReader r(w.Data());
	CHECK(Near(r.Coord24(), 1.5f, 1e-6f));
	CHECK(Near(r.Coord24(), -1.5f, 1e-6f));
	CHECK(Near(r.Coord24(), 0.25f, 1e-6f));
	CHECK(Near(r.Coord24(), 83886.07f, 0.01f));
	CHECK(Near(r.Coord24(), -83886.08f, 0.01f));
	CHECK(r.Coord24() == 0.0f);
	CHECK(Near(r.Coord24(), 83886.07f, 0.01f));
	CHECK(r.Ok());

	const std::vector<uint8_t> shortData = { 1, 2 };
	ByteReader shortReader(shortData);
	shortReader.Coord24();
	CHECK(!shortReader.Ok());
}
