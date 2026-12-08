# Poses

`Pose.h` (header-only) and `Math.h`: quantized character poses for `Tracks`.

## API

- `Vec3` and `Quat` (`Math.h`): plain structs, `Quat` defaults to identity. The game converts from glm.
- `Pose<Bones>`: `Hip`, `HipRotation`, `BoneRotations[Bones]`. `POSE_BYTES<Bones>` = 13 + 3 * Bones (49 for 12).
- `Interpolate(a, b, t)`: hip lerp, rotations slerp along the shortest arc (b is flipped when the dot is negative, normalised lerp when nearly parallel); results are unit length.
- `Extrapolate(a, b, t)`: hip `a + (b - a) * t`, rotations hold b's (extrapolated joint rotations overshoot). `Tracks<K, Pose<N>>::Extrapolates` holds; sampling stops moving at `TracksParams::MaxExtrapolate`.
- `WritePose(writer, pose)` / `ReadPose(reader, pose)`: hip X, Y, Z as `Coord24`, hip rotation as `Quat32`, each bone as `Quat24`, in order. `ReadPose` returns `reader.Ok()`.

## Encodings (`Bytes.h`)

| Encoding | Bytes | Layout |
|---|---|---|
| `Coord24` | 3 | centimetres as a signed 24-bit integer, little-endian, `lround(metres * 100.0)` in double, clamped to [-8388608, 8388607] (about +-83.9 km), NaN to 0 |
| `Quat32` | 4 | smallest three, `U32` LE: bits 31..30 index of the largest component, 29..20, 19..10, 9..0 the other three (X, Y, Z, W order), 10 bits each |
| `Quat24` | 3 | smallest three, 3 bytes LE: bits 23..22 index, 21..15, 14..8, 7..1 the other three, 7 bits each; bit 0 is written 0 and ignored |

Smallest three: the input is normalised in double (a non-finite component or a norm under 1e-12 encodes the identity), the largest-magnitude component is the index (ties to the lowest), all four are negated if it is negative (so `q` and `-q` encode alike), and each of the other three is clamped to +-1/sqrt2 and coded as `lround(v * sqrt2 * H) + H` with `H = 2^(n-1) - 1` (511, 63). Zero is exact, so the identity round-trips exactly; the top code is unused. The decoder rebuilds the largest as `sqrt(max(0, 1 - a^2 - b^2 - c^2))` and normalises; a malformed code above `2H` is clamped, never NaN.

## Error bounds

For each of the three small components the encoder takes the nearest code and the neighbouring code on the other side of the exact value (so the floor and the ceiling of the scaled value), giving 8 candidates. It decodes each as the reader does, keeps the one with the largest |dot| against the normalised input, and on a tie keeps the first in a fixed order that starts with the all-nearest candidate. The wire is unchanged. Measured over 100k seeded random unit quaternions (Box-Muller on `std::mt19937`, `tests/BytesTests.cpp`): `Quat32` worst 0.145 deg (plain rounding gave 0.228; bound 0.15), `Quat24` worst 1.199 deg (plain rounding 1.875; bound 1.2). `Coord24` stays within 0.5 cm.

The simulated 20 Hz ragdoll feed (`tests/PoseTests.cpp`, lag 100 ms, jitter 30 ms, 10 % loss): worst hip error 0.017 m (bound 0.026), worst joint error 20.7 deg (bound 31) at bones turning up to 4.3 rad/s; the joint error is the held rotation while `Tracks` extrapolates past the newest sample. Over samples whose render time lies inside the received data (interpolated) the worst joint error is 1.16 deg (bound 1.75), which is the quantisation.

## Budget

Four players at 20 Hz with epochs on, one `Pose<12>` each per round: a client receives one packet of 178 B (message id 1, epoch stamp 2, group count 1, then 3 groups of time 4 + count 1 + entry 4 + 49) and sends 62 B. With 40 B of UDP/IP and ENet headers per packet that is 20 x (178 + 40) = 4360 B/s down and 2040 B/s up, under the 6000 B/s budget (`PoseBudget...` pins both payloads). The host sends one packet per client when it updates after its clients, so the relays and its own tracks leave together. A batch of four entries is one packet of 221 B.
