#pragma once

#include <string_view>

namespace coop
{
namespace voice_acoustic
{
struct AcousticProfile
{
	float gain = 1.f;
	float decay = 1.f;
	float predelay_ms = 0.f;
	float damping = 1.f;
	float crossfeed = 0.12f;
};

struct LevelAcoustics
{
	std::string_view level;
	AcousticProfile profile;
};

// These shape the sound zones authored for each level. The zone still controls whether the listener is indoors.
inline constexpr LevelAcoustics kLevelAcoustics[] = {
	{"jupiter",                  {1.17f, 0.94f,  8.f, 0.89f, 0.09f}},
	{"jupiter_underground",      {1.23f, 1.21f, 22.f, 0.71f, 0.07f}},
	{"k00_marsh",                {0.83f, 0.59f,  0.f, 0.59f, 0.24f}},
	{"k01_darkscape",            {1.02f, 0.80f,  9.f, 0.69f, 0.16f}},
	{"k02_trucks_cemetery",      {0.93f, 0.66f,  4.f, 0.84f, 0.22f}},
	{"l01_escape",              {0.91f, 0.63f,  2.f, 0.79f, 0.23f}},
	{"l02_garbage",             {1.02f, 0.76f,  6.f, 0.91f, 0.17f}},
	{"l03_agroprom",            {1.12f, 0.87f, 10.f, 0.84f, 0.14f}},
	{"l03u_agr_underground",    {1.15f, 0.75f,  4.f, 0.63f, 0.19f}},
	{"l04_darkvalley",          {1.09f, 0.82f,  6.f, 0.77f, 0.13f}},
	{"l04u_labx18",             {1.24f, 0.93f, 10.f, 1.04f, 0.11f}},
	{"l05_bar",                 {0.90f, 0.71f,  0.f, 0.83f, 0.20f}},
	{"l06_rostok",              {1.16f, 0.90f,  9.f, 0.94f, 0.10f}},
	{"l07_military",            {0.96f, 0.69f,  3.f, 0.82f, 0.18f}},
	{"l08_yantar",              {0.99f, 0.81f,  7.f, 0.73f, 0.17f}},
	{"l08u_brainlab",           {1.30f, 1.08f, 15.f, 0.87f, 0.09f}},
	{"l09_deadcity",            {1.04f, 0.78f,  5.f, 0.74f, 0.19f}},
	{"l10_limansk",             {1.06f, 0.92f,  9.f, 0.75f, 0.15f}},
	{"l10_radar",               {1.15f, 0.98f, 12.f, 0.79f, 0.13f}},
	{"l10_red_forest",          {0.89f, 0.62f,  4.f, 0.65f, 0.23f}},
	{"l10u_bunker",             {1.03f, 0.57f,  0.f, 0.74f, 0.25f}},
	{"l11_hospital",            {1.26f, 1.17f, 18.f, 1.01f, 0.09f}},
	{"l11_pripyat",             {1.11f, 0.91f, 12.f, 0.83f, 0.11f}},
	{"l12_stancia",             {1.18f, 1.02f, 14.f, 0.88f, 0.09f}},
	{"l12_stancia_2",           {1.25f, 1.11f, 17.f, 0.94f, 0.07f}},
	{"l12u_control_monolith",   {1.35f, 1.27f, 22.f, 0.98f, 0.06f}},
	{"l12u_sarcofag",           {1.34f, 1.32f, 26.f, 0.67f, 0.05f}},
	{"l13_generators",          {1.21f, 1.04f, 14.f, 0.81f, 0.08f}},
	{"l13u_warlab",             {1.20f, 1.00f, 13.f, 0.72f, 0.10f}},
	{"labx8",                    {1.29f, 1.14f, 18.f, 1.17f, 0.08f}},
	{"pripyat",                  {1.16f, 0.96f, 11.f, 0.86f, 0.10f}},
	{"y04_pole",                {1.00f, 0.72f,  5.f, 0.78f, 0.18f}},
	{"zaton",                    {1.09f, 0.72f,  8.f, 1.05f, 0.18f}},
};

inline constexpr AcousticProfile kDefaultAcousticProfile{};

inline constexpr const AcousticProfile& acoustic_profile(std::string_view level) noexcept
{
	for (const auto& entry : kLevelAcoustics)
		if (entry.level == level)
			return entry.profile;
	return kDefaultAcousticProfile;
}
} // namespace voice_acoustic
} // namespace coop
