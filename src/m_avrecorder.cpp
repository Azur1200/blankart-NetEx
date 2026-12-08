// RING RACERS
//-----------------------------------------------------------------------------
// Copyright (C) 2023 by James Robert Roman
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>

#include <fmt/format.h>
#include <tcb/span.hpp>

#include "cxxutil.hpp"
#include "m_avrecorder.hpp"
#include "media/options.hpp"

#include "command.h"
#include "i_sound.h"
#include "m_avrecorder.h"
#include "m_fixed.h"
#include "screen.h"	  // vid global
#include "st_stuff.h" // st_palette
#include "v_video.h"  // pLocalPalette

#ifdef HWRENDER
#include "hardware/hw_main.h"
#endif

using namespace srb2::media;

namespace
{

namespace Res
{

// Using an unscoped enum here so it can implicitly cast to
// int (in CV_PossibleValue_t). Wrap this in a namespace so
// access is still scoped. E.g. Res::kGame

enum : int32_t
{
	kGame, // user chosen resolution, vid.width
	kBase, // smallest version maintaining aspect ratio, vid.width / vid.dupx
	kBase2x,
	kBase4x,
	kWindow, // window size (monitor in fullscreen), vid.realwidth
	kCustom, // movie_custom_resolution
};

}; // namespace Res

CV_PossibleValue_t movie_resolution_cons_t[] = {
	{Res::kGame, "Native"},
	{Res::kBase, "Small"},
	{Res::kBase2x, "Medium"},
	{Res::kBase4x, "Large"},
	{Res::kWindow, "Window"},
	{Res::kCustom, "Custom"},
	{0, NULL}};

CV_PossibleValue_t movie_limit_cons_t[] = {{1, "MIN"}, {INT32_MAX, "MAX"}, {0, "Unlimited"}, {0, NULL}};

}; // namespace

consvar_t cv_movie_resolution = CVAR_INIT("movie_resolution", "Medium", CV_SAVE, movie_resolution_cons_t, NULL);
consvar_t cv_movie_custom_resolution = CVAR_INIT("movie_custom_resolution", "640x400", CV_SAVE, NULL, NULL);

consvar_t cv_movie_fps = CVAR_INIT("movie_fps", "60", CV_SAVE, CV_Natural, NULL);
consvar_t cv_movie_showfps = CVAR_INIT("movie_showfps", "Yes", CV_SAVE, CV_YesNo, NULL);

consvar_t cv_movie_sound = CVAR_INIT("movie_sound", "On", CV_SAVE, CV_OnOff, NULL);

consvar_t cv_movie_duration = CVAR_INIT("movie_duration", "Unlimited", CV_SAVE | CV_FLOAT, movie_limit_cons_t, NULL);
consvar_t cv_movie_size = CVAR_INIT("movie_size", "25.0", CV_SAVE | CV_FLOAT, movie_limit_cons_t, NULL);

std::shared_ptr<AVRecorder> g_av_recorder;

void M_AVRecorder_AddCommands(void)
{
	CV_RegisterVar(&cv_movie_custom_resolution);
	CV_RegisterVar(&cv_movie_duration);
	CV_RegisterVar(&cv_movie_fps);
	CV_RegisterVar(&cv_movie_resolution);
	CV_RegisterVar(&cv_movie_showfps);
	CV_RegisterVar(&cv_movie_size);
	CV_RegisterVar(&cv_movie_sound);

	srb2::media::Options::register_all();
}

static AVRecorder::Config configure()
{
	AVRecorder::Config cfg {};

	if (cv_movie_duration.value > 0)
	{
		cfg.max_duration = std::chrono::duration<float>(FixedToFloat(cv_movie_duration.value));
	}

	if (cv_movie_size.value > 0)
	{
		cfg.max_size = FixedToFloat(cv_movie_size.value) * 1024 * 1024;
	}

	if (sound_started && cv_movie_sound.value)
	{
		cfg.audio = AVRecorder::Config::Audio { 44100 };
	}

	cfg.video = AVRecorder::Config::Video { };
	AVRecorder::Config::Video& v = *cfg.video;
	v.frame_rate = cv_movie_fps.value;

	auto basex = [&v](int scale)
	{
		v.width = vid.width / vid.dup * scale;
		v.height = vid.height / vid.dup * scale;
	};

	switch (cv_movie_resolution.value)
	{
	case Res::kGame:
		v.width = vid.width;
		v.height = vid.height;
		break;

	case Res::kBase:
		basex(1);
		break;

	case Res::kBase2x:
		basex(2);
		break;

	case Res::kBase4x:
		basex(4);
		break;

	case Res::kWindow:
		v.width = vid.width;
		v.height = vid.height;
		break;

	case Res::kCustom:
		if (sscanf(cv_movie_custom_resolution.string, "%dx%d", &v.width, &v.height) != 2)
		{
			throw std::invalid_argument(fmt::format(
				"Bad movie_custom_resolution '{}', should be <width>x<height> (e.g. 640x400)",
				cv_movie_custom_resolution.string
			));
		}
		break;

	default:
		SRB2_ASSERT(false);
	}

	return cfg;
}

dboolean M_AVRecorder_Open(const char* filename)
{
	try
	{
		AVRecorder::Config cfg = configure();

		cfg.file_name = filename;

		g_av_recorder = std::make_shared<AVRecorder>(cfg);

		I_UpdateAudioRecorder();

		return true;
	}
	catch (const std::exception& ex)
	{
		CONS_Alert(CONS_ERROR, "Exception starting video recorder: %s\n", ex.what());
		return false;
	}
}

void M_AVRecorder_Close(void)
{
	g_av_recorder.reset();

	I_UpdateAudioRecorder();
}

const char* M_AVRecorder_GetFileExtension(void)
{
	return AVRecorder::file_extension();
}

const char* M_AVRecorder_GetCurrentFormat(void)
{
	SRB2_ASSERT(g_av_recorder != nullptr);

	return g_av_recorder->format_name();
}

void M_AVRecorder_PrintCurrentConfiguration(void)
{
	SRB2_ASSERT(g_av_recorder != nullptr);

	g_av_recorder->print_configuration();
}

dboolean M_AVRecorder_IsExpired(void)
{
	SRB2_ASSERT(g_av_recorder != nullptr);

	return g_av_recorder->invalid();
}

void M_AVRecorder_DrawFrameRate(void)
{
	if (!cv_movie_showfps.value || !g_av_recorder)
	{
		return;
	}

	g_av_recorder->draw_statistics();
}

void M_AVRecorder_CopySoftwareScreen(void)
{
	SRB2_ASSERT(g_av_recorder != nullptr);

	auto frame = g_av_recorder->new_staging_video_frame(vid.width, vid.height);

	if (!frame)
	{
		return;
	}

	tcb::span<RGBA_t> pal(&pLocalPalette[std::max(st_palette, 0) * 256], 256);
	uint8_t *screen = vid.screens[0];
	tcb::span<uint8_t> linear((uint8_t *)malloc(3 * vid.width * vid.height), 3 * vid.width * vid.height);

	// convert palette indexes to rgb8
	for (int y = 0; y < vid.height; ++y)
	{
		for (int x = 0; x < vid.width; ++x)
		{
			int index = y * vid.width + x;
			const RGBA_t &c = pal[screen[index]];

			linear[index * 3] = c.s.red;
			linear[index * 3 + 1] = c.s.green;
			linear[index * 3 + 2] = c.s.blue;
		}
	}

	std::copy(linear.begin(), linear.end(), frame->screen.begin());

	free(linear.data());
	g_av_recorder->push_staging_video_frame(std::move(frame));
}

void M_AVRecorder_CopyOpenGLScreen(void)
{
	SRB2_ASSERT(g_av_recorder != nullptr);

	auto frame = g_av_recorder->new_staging_video_frame(vid.width, vid.height);

	if (!frame)
	{
		return;
	}

	uint8_t *linear = HWR_GetScreenshot(1);
	tcb::span<const std::byte> data = tcb::as_bytes(tcb::span(linear, 3 * vid.width * vid.height));

	auto data_begin = reinterpret_cast<const uint8_t *>(data.data());
	auto data_end = reinterpret_cast<const uint8_t *>(data.data() + data.size_bytes());
	std::copy(data_begin, data_end, frame->screen.begin());
	g_av_recorder->push_staging_video_frame(std::move(frame));
	//free(linear); // Allocated 'statically', no need to free now
}
