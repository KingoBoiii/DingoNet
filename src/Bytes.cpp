#include "DingoNet/Bytes.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace Dingo::Net
{

	namespace
	{

		float Wrap360(float degrees)
		{
			if (!std::isfinite(degrees))
			{
				return 0.0f;
			}
			const float wrapped = std::fmod(degrees, 360.0f);
			return wrapped < 0.0f ? wrapped + 360.0f : wrapped;
		}

		float ZeroIfNan(float value)
		{
			return std::isnan(value) ? 0.0f : value;
		}

		template<typename T>
		T ReadLittleEndian(const uint8_t* bytes)
		{
			T value = 0;
			for (size_t i = 0; i < sizeof(T); i++)
			{
				value |= static_cast<T>(static_cast<T>(bytes[i]) << (i * 8));
			}
			return value;
		}

		constexpr double SQRT2 = 1.41421356237309504880;

		struct QuatCode
		{
			uint32_t Index = 3;
			uint32_t Parts[3] = { 0, 0, 0 };
		};

		Quat DecodeQuat(const QuatCode& code, int bits);

		QuatCode EncodeQuat(const Quat& rotation, int bits)
		{
			const uint32_t half = (1u << (bits - 1)) - 1;
			const double c[4] = { rotation.X, rotation.Y, rotation.Z, rotation.W };
			double norm = 0.0;
			bool finite = true;
			for (const double v : c)
			{
				finite = finite && std::isfinite(v);
				norm += v * v;
			}
			double u[4] = { 0.0, 0.0, 0.0, 1.0 };
			if (finite && std::sqrt(norm) >= 1e-12)
			{
				norm = std::sqrt(norm);
				for (int i = 0; i < 4; i++)
				{
					u[i] = c[i] / norm;
				}
			}

			uint32_t index = 0;
			for (uint32_t i = 1; i < 4; i++)
			{
				if (std::fabs(u[i]) > std::fabs(u[index]))
				{
					index = i;
				}
			}
			const double sign = u[index] < 0.0 ? -1.0 : 1.0;

			uint32_t options[3][2];
			int slot = 0;
			for (uint32_t i = 0; i < 4; i++)
			{
				if (i == index)
				{
					continue;
				}
				const double v = std::clamp(u[i] * sign, -1.0 / SQRT2, 1.0 / SQRT2);
				const double scaled = v * SQRT2 * half + half;
				const double nearest = static_cast<double>(std::lround(scaled));
				const double other = scaled < nearest ? nearest - 1.0 : nearest + 1.0;
				options[slot][0] = static_cast<uint32_t>(nearest);
				options[slot][1] = static_cast<uint32_t>(std::clamp(other, 0.0, 2.0 * half));
				slot++;
			}

			QuatCode best;
			best.Index = index;
			double bestDot = -1.0;
			for (uint32_t mask = 0; mask < 8; mask++)
			{
				QuatCode candidate;
				candidate.Index = index;
				for (uint32_t k = 0; k < 3; k++)
				{
					candidate.Parts[k] = options[k][(mask >> k) & 1u];
				}
				const Quat decoded = DecodeQuat(candidate, bits);
				const double dot = std::fabs(static_cast<double>(decoded.X) * u[0] + static_cast<double>(decoded.Y) * u[1] + static_cast<double>(decoded.Z) * u[2] + static_cast<double>(decoded.W) * u[3]);
				if (dot > bestDot)
				{
					bestDot = dot;
					best = candidate;
				}
			}
			return best;
		}

		Quat DecodeQuat(const QuatCode& code, int bits)
		{
			const uint32_t half = (1u << (bits - 1)) - 1;
			double u[4] = { 0.0, 0.0, 0.0, 0.0 };
			double sum = 0.0;
			int slot = 0;
			for (uint32_t i = 0; i < 4; i++)
			{
				if (i == code.Index)
				{
					continue;
				}
				const double v = std::clamp((static_cast<double>(code.Parts[slot++]) - half) / (half * SQRT2), -1.0 / SQRT2, 1.0 / SQRT2);
				u[i] = v;
				sum += v * v;
			}
			u[code.Index] = std::sqrt((std::max)(0.0, 1.0 - sum));
			const double norm = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2] + u[3] * u[3]);
			return { static_cast<float>(u[0] / norm), static_cast<float>(u[1] / norm), static_cast<float>(u[2] / norm), static_cast<float>(u[3] / norm) };
		}

	}

	void ByteWriter::U16(uint16_t value)
	{
		m_Data.push_back(static_cast<uint8_t>(value));
		m_Data.push_back(static_cast<uint8_t>(value >> 8));
	}

	void ByteWriter::U32(uint32_t value)
	{
		U16(static_cast<uint16_t>(value));
		U16(static_cast<uint16_t>(value >> 16));
	}

	void ByteWriter::U64(uint64_t value)
	{
		U32(static_cast<uint32_t>(value));
		U32(static_cast<uint32_t>(value >> 32));
	}

	void ByteWriter::F32(float value)
	{
		uint32_t bits;
		std::memcpy(&bits, &value, sizeof(bits));
		U32(bits);
	}

	void ByteWriter::Str(std::string_view text)
	{
		const size_t length = (std::min)(text.size(), size_t{ 255 });
		U8(static_cast<uint8_t>(length));
		m_Data.insert(m_Data.end(), text.begin(), text.begin() + length);
	}

	void ByteWriter::Coord(float metres)
	{
		const float centimetres = std::clamp(ZeroIfNan(metres) * 100.0f, -32768.0f, 32767.0f);
		I16(static_cast<int16_t>(std::lround(centimetres)));
	}

	void ByteWriter::Angle16(float degrees)
	{
		U16(static_cast<uint16_t>(std::lround(Wrap360(degrees) / 360.0f * 65536.0f) & 0xFFFF));
	}

	void ByteWriter::Angle8(float degrees)
	{
		U8(static_cast<uint8_t>(std::lround(Wrap360(degrees) / 360.0f * 256.0f) & 0xFF));
	}

	void ByteWriter::Unit8(float fraction)
	{
		U8(static_cast<uint8_t>(std::lround(std::clamp(ZeroIfNan(fraction), 0.0f, 1.0f) * 255.0f)));
	}

	void ByteWriter::Coord24(float metres)
	{
		const double centimetres = std::isnan(metres) ? 0.0 : std::clamp(static_cast<double>(metres) * 100.0, -8388608.0, 8388607.0);
		const uint32_t bits = static_cast<uint32_t>(static_cast<int32_t>(std::lround(centimetres))) & 0xFFFFFFu;
		U8(static_cast<uint8_t>(bits));
		U8(static_cast<uint8_t>(bits >> 8));
		U8(static_cast<uint8_t>(bits >> 16));
	}

	void ByteWriter::Quat32(const Quat& rotation)
	{
		const QuatCode code = EncodeQuat(rotation, 10);
		U32((code.Index << 30) | (code.Parts[0] << 20) | (code.Parts[1] << 10) | code.Parts[2]);
	}

	void ByteWriter::Quat24(const Quat& rotation)
	{
		const QuatCode code = EncodeQuat(rotation, 7);
		const uint32_t bits = (code.Index << 22) | (code.Parts[0] << 15) | (code.Parts[1] << 8) | (code.Parts[2] << 1);
		U8(static_cast<uint8_t>(bits));
		U8(static_cast<uint8_t>(bits >> 8));
		U8(static_cast<uint8_t>(bits >> 16));
	}

	bool ByteReader::Need(size_t bytes)
	{
		if (m_Failed || Remaining() < bytes)
		{
			m_Failed = true;
			return false;
		}
		return true;
	}

	uint8_t ByteReader::U8()
	{
		if (!Need(1))
		{
			return 0;
		}
		return m_Data[m_Position++];
	}

	uint16_t ByteReader::U16()
	{
		if (!Need(2))
		{
			return 0;
		}
		const uint16_t value = ReadLittleEndian<uint16_t>(m_Data.data() + m_Position);
		m_Position += 2;
		return value;
	}

	uint32_t ByteReader::U32()
	{
		if (!Need(4))
		{
			return 0;
		}
		const uint32_t value = ReadLittleEndian<uint32_t>(m_Data.data() + m_Position);
		m_Position += 4;
		return value;
	}

	uint64_t ByteReader::U64()
	{
		if (!Need(8))
		{
			return 0;
		}
		const uint64_t value = ReadLittleEndian<uint64_t>(m_Data.data() + m_Position);
		m_Position += 8;
		return value;
	}

	float ByteReader::F32()
	{
		const uint32_t bits = U32();
		float value;
		std::memcpy(&value, &bits, sizeof(value));
		return value;
	}

	std::string ByteReader::Str()
	{
		const size_t length = U8();
		if (!Need(length))
		{
			return {};
		}
		std::string text(reinterpret_cast<const char*>(m_Data.data() + m_Position), length);
		m_Position += length;
		return text;
	}

	uint8_t PeekU8(std::span<const uint8_t> packet)
	{
		return packet.empty() ? 0 : packet[0];
	}

	float ByteReader::Coord24()
	{
		const uint32_t b0 = U8();
		const uint32_t b1 = U8();
		const uint32_t b2 = U8();
		int32_t value = static_cast<int32_t>(b0 | (b1 << 8) | (b2 << 16));
		if (value & 0x800000)
		{
			value -= 0x1000000;
		}
		return static_cast<float>(value / 100.0);
	}

	Quat ByteReader::Quat32()
	{
		const uint32_t bits = U32();
		QuatCode code;
		code.Index = bits >> 30;
		code.Parts[0] = (bits >> 20) & 0x3FF;
		code.Parts[1] = (bits >> 10) & 0x3FF;
		code.Parts[2] = bits & 0x3FF;
		return DecodeQuat(code, 10);
	}

	Quat ByteReader::Quat24()
	{
		const uint32_t b0 = U8();
		const uint32_t b1 = U8();
		const uint32_t b2 = U8();
		const uint32_t bits = b0 | (b1 << 8) | (b2 << 16);
		QuatCode code;
		code.Index = bits >> 22;
		code.Parts[0] = (bits >> 15) & 0x7F;
		code.Parts[1] = (bits >> 8) & 0x7F;
		code.Parts[2] = (bits >> 1) & 0x7F;
		return DecodeQuat(code, 7);
	}

}
