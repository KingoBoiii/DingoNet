#pragma once

#include "DingoNet/Bytes.h"
#include "DingoNet/Math.h"

#include <array>
#include <cmath>
#include <cstddef>

namespace Dingo::Net
{

	template<size_t Bones>
	struct Pose
	{
		Vec3 Hip;
		Quat HipRotation;
		std::array<Quat, Bones> BoneRotations;
	};

	template<size_t Bones>
	inline constexpr size_t POSE_BYTES = 13 + 3 * Bones;

	namespace Internal
	{

		inline Quat Slerp(const Quat& a, const Quat& b, double t)
		{
			double bx = b.X;
			double by = b.Y;
			double bz = b.Z;
			double bw = b.W;
			double dot = a.X * bx + a.Y * by + a.Z * bz + a.W * bw;
			if (dot < 0.0)
			{
				bx = -bx;
				by = -by;
				bz = -bz;
				bw = -bw;
				dot = -dot;
			}

			double wa = 1.0 - t;
			double wb = t;
			if (dot < 0.9995)
			{
				const double angle = std::acos(dot);
				const double s = std::sin(angle);
				wa = std::sin((1.0 - t) * angle) / s;
				wb = std::sin(t * angle) / s;
			}

			const double x = wa * a.X + wb * bx;
			const double y = wa * a.Y + wb * by;
			const double z = wa * a.Z + wb * bz;
			const double w = wa * a.W + wb * bw;
			const double norm = std::sqrt(x * x + y * y + z * z + w * w);
			if (!(norm > 1e-12))
			{
				return a;
			}
			return { static_cast<float>(x / norm), static_cast<float>(y / norm), static_cast<float>(z / norm), static_cast<float>(w / norm) };
		}

		inline Vec3 LerpVec(const Vec3& a, const Vec3& b, double t)
		{
			return {
				static_cast<float>(a.X + (static_cast<double>(b.X) - a.X) * t),
				static_cast<float>(a.Y + (static_cast<double>(b.Y) - a.Y) * t),
				static_cast<float>(a.Z + (static_cast<double>(b.Z) - a.Z) * t)
			};
		}

	}

	template<size_t Bones>
	Pose<Bones> Interpolate(const Pose<Bones>& a, const Pose<Bones>& b, double t)
	{
		Pose<Bones> result;
		result.Hip = Internal::LerpVec(a.Hip, b.Hip, t);
		result.HipRotation = Internal::Slerp(a.HipRotation, b.HipRotation, t);
		for (size_t i = 0; i < Bones; i++)
		{
			result.BoneRotations[i] = Internal::Slerp(a.BoneRotations[i], b.BoneRotations[i], t);
		}
		return result;
	}

	template<size_t Bones>
	Pose<Bones> Extrapolate(const Pose<Bones>& a, const Pose<Bones>& b, double t)
	{
		Pose<Bones> result = b;
		result.Hip = Internal::LerpVec(a.Hip, b.Hip, t);
		return result;
	}

	template<size_t Bones>
	void WritePose(ByteWriter& writer, const Pose<Bones>& pose)
	{
		writer.Coord24(pose.Hip.X);
		writer.Coord24(pose.Hip.Y);
		writer.Coord24(pose.Hip.Z);
		writer.Quat32(pose.HipRotation);
		for (const Quat& bone : pose.BoneRotations)
		{
			writer.Quat24(bone);
		}
	}

	template<size_t Bones>
	bool ReadPose(ByteReader& reader, Pose<Bones>& pose)
	{
		pose.Hip.X = reader.Coord24();
		pose.Hip.Y = reader.Coord24();
		pose.Hip.Z = reader.Coord24();
		pose.HipRotation = reader.Quat32();
		for (Quat& bone : pose.BoneRotations)
		{
			bone = reader.Quat24();
		}
		return reader.Ok();
	}

}
