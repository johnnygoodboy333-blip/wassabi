// imgui-notify by patrickcjk
// https://github.com/patrickcjk/imgui-notify

#ifndef IMGUI_NOTIFY
#define IMGUI_NOTIFY

#pragma once
#include <vector>
#include <string>
#include <chrono>
#include "../imgui.h"
#include "renderer/ui/blaze_theme.hpp"

#define NOTIFY_MAX_MSG_LENGTH			4096		// Max message content length
#define NOTIFY_PADDING_X				20.f		// Bottom-left X padding
#define NOTIFY_PADDING_Y				20.f		// Bottom-left Y padding
#define NOTIFY_PADDING_MESSAGE_Y		10.f		// Padding Y between each message
#define NOTIFY_FADE_IN_OUT_TIME			150			// Fade in and out duration
#define NOTIFY_DEFAULT_DISMISS			3000		// Auto dismiss after X ms (default, applied only if no data provided in constructors)
#define NOTIFY_OPACITY					1.0f		// 0-1 Toast opacity
#define NOTIFY_TOAST_FLAGS				ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoFocusOnAppearing
// Comment out if you don't want any separator between title and content
#define NOTIFY_USE_SEPARATOR

#define NOTIFY_INLINE					inline
#define NOTIFY_NULL_OR_EMPTY(str)		(!str ||! strlen(str))
#define NOTIFY_FORMAT(fn, format, ...)	if (format) { va_list args; va_start(args, format); fn(format, args, ##__VA_ARGS__); va_end(args); }

typedef int ImGuiToastType;
typedef int ImGuiToastPhase;
typedef int ImGuiToastPos;

enum ImGuiToastType_
{
	ImGuiToastType_None,
	ImGuiToastType_Success,
	ImGuiToastType_Warning,
	ImGuiToastType_Error,
	ImGuiToastType_Info,
	ImGuiToastType_COUNT
};

enum ImGuiToastPhase_
{
	ImGuiToastPhase_FadeIn,
	ImGuiToastPhase_Wait,
	ImGuiToastPhase_FadeOut,
	ImGuiToastPhase_Expired,
	ImGuiToastPhase_COUNT
};

enum ImGuiToastPos_
{
	ImGuiToastPos_TopLeft,
	ImGuiToastPos_TopCenter,
	ImGuiToastPos_TopRight,
	ImGuiToastPos_BottomLeft,
	ImGuiToastPos_BottomCenter,
	ImGuiToastPos_BottomRight,
	ImGuiToastPos_Center,
	ImGuiToastPos_COUNT
};

class ImGuiToast
{
private:
	ImGuiToastType	type = ImGuiToastType_None;
	char			title[NOTIFY_MAX_MSG_LENGTH];
	char			content[NOTIFY_MAX_MSG_LENGTH];
	int				dismiss_time = NOTIFY_DEFAULT_DISMISS;
	uint64_t		creation_time = 0;

private:
	// Setters

	NOTIFY_INLINE auto set_title(const char* format, va_list args) { vsnprintf(this->title, sizeof(this->title), format, args); }

	NOTIFY_INLINE auto set_content(const char* format, va_list args) { vsnprintf(this->content, sizeof(this->content), format, args); }

public:

	NOTIFY_INLINE auto set_title(const char* format, ...) -> void { NOTIFY_FORMAT(this->set_title, format); }

	NOTIFY_INLINE auto set_content(const char* format, ...) -> void { NOTIFY_FORMAT(this->set_content, format); }

	NOTIFY_INLINE auto set_type(const ImGuiToastType& type) -> void { IM_ASSERT(type < ImGuiToastType_COUNT); this->type = type; };

public:
	// Getters

	NOTIFY_INLINE auto get_title() -> char* { return this->title; };

	NOTIFY_INLINE auto get_default_title() -> const char*
	{
		if (!strlen(this->title))
		{
			switch (this->type)
			{
			case ImGuiToastType_None:
				return NULL;
			case ImGuiToastType_Success:
				return "SherSploitt";
			case ImGuiToastType_Warning:
				return "SherSploitt";
			case ImGuiToastType_Error:
				return "SherSploitt";
			case ImGuiToastType_Info:
				return "SherSploitt";
			default:
				return NULL;
			}
		}

		return this->title;
	};

	NOTIFY_INLINE auto get_type() -> const ImGuiToastType& { return this->type; };
	NOTIFY_INLINE auto get_dismiss_time() const -> int { return this->dismiss_time; };

	NOTIFY_INLINE auto get_color() -> const ImVec4
	{
		switch (this->type)
		{
		case ImGuiToastType_None:
			return { 1.f, 1.f, 1.f, 1.f };
		case ImGuiToastType_Success:
			return { 0.2f, 0.9f, 0.35f, 1.f };
		case ImGuiToastType_Warning:
			return { 1.f, 0.85f, 0.2f, 1.f };
		case ImGuiToastType_Error:
			return { 1.f, 0.3f, 0.3f, 1.f };
		case ImGuiToastType_Info:
			return { 0.25f, 0.65f, 1.f, 1.f };
		default:
			return { 1.f, 1.f, 1.f, 1.f };
		}
	}

	NOTIFY_INLINE auto get_icon() -> const char*
	{
		// Icons disabled - Font Awesome not loaded
		return NULL;
	}

	NOTIFY_INLINE auto get_content() -> char* { return this->content; };

	NOTIFY_INLINE auto get_elapsed_time() { return get_tick_count() - this->creation_time; }

	NOTIFY_INLINE auto get_phase() -> const ImGuiToastPhase
	{
		const auto elapsed = get_elapsed_time();

		if (elapsed > NOTIFY_FADE_IN_OUT_TIME + this->dismiss_time + NOTIFY_FADE_IN_OUT_TIME)
		{
			return ImGuiToastPhase_Expired;
		}
		else if (elapsed > NOTIFY_FADE_IN_OUT_TIME + this->dismiss_time)
		{
			return ImGuiToastPhase_FadeOut;
		}
		else if (elapsed > NOTIFY_FADE_IN_OUT_TIME)
		{
			return ImGuiToastPhase_Wait;
		}
		else
		{
			return ImGuiToastPhase_FadeIn;
		}
	}

	NOTIFY_INLINE auto get_fade_percent() -> const float
	{
		const auto phase = get_phase();
		const auto elapsed = get_elapsed_time();

		if (phase == ImGuiToastPhase_FadeIn)
		{
			return ((float)elapsed / (float)NOTIFY_FADE_IN_OUT_TIME) * NOTIFY_OPACITY;
		}
		else if (phase == ImGuiToastPhase_FadeOut)
		{
			return (1.f - (((float)elapsed - (float)NOTIFY_FADE_IN_OUT_TIME - (float)this->dismiss_time) / (float)NOTIFY_FADE_IN_OUT_TIME)) * NOTIFY_OPACITY;
		}

		return 1.f * NOTIFY_OPACITY;
	}

	NOTIFY_INLINE static auto get_tick_count() -> const unsigned long long
	{
		using namespace std::chrono;
		return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
	}

public:
	// Constructors

	ImGuiToast(ImGuiToastType type, int dismiss_time = NOTIFY_DEFAULT_DISMISS)
	{
		IM_ASSERT(type < ImGuiToastType_COUNT);

		this->type = type;
		this->dismiss_time = dismiss_time;
		this->creation_time = get_tick_count();

		memset(this->title, 0, sizeof(this->title));
		memset(this->content, 0, sizeof(this->content));
	}

	ImGuiToast(ImGuiToastType type, const char* format, ...) : ImGuiToast(type) { NOTIFY_FORMAT(this->set_content, format); }

	ImGuiToast(ImGuiToastType type, int dismiss_time, const char* format, ...) : ImGuiToast(type, dismiss_time) { NOTIFY_FORMAT(this->set_content, format); }
};

namespace ImGui
{
	NOTIFY_INLINE std::vector<ImGuiToast> notifications;
	NOTIFY_INLINE std::vector<ImDrawList*> notification_draw_lists;

	NOTIFY_INLINE bool IsNotificationDrawList(ImDrawList* list)
	{
		for (ImDrawList* candidate : notification_draw_lists)
		{
			if (candidate == list)
				return true;
		}
		return false;
	}

	/// <summary>
	/// Insert a new toast in the list
	/// </summary>
	NOTIFY_INLINE void InsertNotification(const ImGuiToast& toast)
	{
		notifications.push_back(toast);
	}

	/// <summary>
	/// Remove a toast from the list by its index
	/// </summary>
	/// <param name="index">index of the toast to remove</param>
	NOTIFY_INLINE void RemoveNotification(int index)
	{
		notifications.erase(notifications.begin() + index);
	}

	NOTIFY_INLINE ImU32 ToastAlpha(ImU32 color, float alpha)
	{
		if (alpha < 0.f)
			alpha = 0.f;
		if (alpha > 1.f)
			alpha = 1.f;
		const ImU32 a = static_cast<ImU32>(((color >> IM_COL32_A_SHIFT) & 0xFF) * alpha + 0.5f);
		return (color & ~IM_COL32_A_MASK) | (a << IM_COL32_A_SHIFT);
	}

	namespace notify_host
	{
		extern float g_scale;
		extern float g_win_x, g_win_y, g_win_w, g_win_h;
		typedef void (*DrawIconFn)(ImDrawList*, int, ImVec2, float, ImU32);
		extern DrawIconFn g_draw_icon;
		extern int g_icon_info, g_icon_success, g_icon_warn, g_icon_error;
	}

	/// <summary>
	/// Render toasts, call at the end of your rendering!
	/// BlazeUI toast cards (mockup .toast): popup-glass card, accent-soft icon
	/// tile, title + muted content, bottom accent progress bar. Always anchored
	/// to the bottom-left of the game viewport, independent of whether the
	/// internal panel is open or what size/position it has.
	/// </summary>
	NOTIFY_INLINE void RenderNotifications()
	{
		const ImGuiViewport* vp = GetMainViewport();
		const ImVec2 vp_pos = vp ? vp->Pos : ImVec2(0.0f, 0.0f);
		const ImVec2 vp_size = vp ? vp->Size : GetIO().DisplaySize;
		notification_draw_lists.clear();
		if (notifications.empty())
			return;

		for (size_t i = 0; i < notifications.size();)
		{
			if (notifications[i].get_phase() == ImGuiToastPhase_Expired)
				RemoveNotification(static_cast<int>(i));
			else
				++i;
		}
		if (notifications.empty())
			return;

		ImDrawList* dl = GetForegroundDrawList();
		notification_draw_lists.push_back(dl);

		ImFont* font = GetFont();
		ImFont* reg = GetIO().Fonts->Fonts.Size > 3 ? GetIO().Fonts->Fonts[3] : font;
		if (!font || !reg)
			return;

		const float s = notify_host::g_scale > 0.1f ? notify_host::g_scale : 1.0f;
		const auto& d = module::core::graphics::ui::blaze::g;
		const ImU32 card_bg = d.popup_glass;
		const ImU32 border = IM_COL32(255, 255, 255, 18);
		const ImU32 title_col = d.text;
		const ImU32 content_col = d.muted;
		const ImU32 accent = d.accent;
		const ImU32 accent_light = d.accent_light;
		const ImU32 accent_soft = d.accent_soft;
		const ImU32 danger = IM_COL32(0xF0, 0x6A, 0x78, 255);
		const ImU32 danger_bg = IM_COL32(0x38, 0x22, 0x2B, 255);
		const ImU32 warn = IM_COL32(0xF5, 0xB9, 0x4C, 255);
		const ImU32 warn_bg = IM_COL32(0x35, 0x2D, 0x1F, 255);
		const ImU32 success = IM_COL32(0x4A, 0xDE, 0x80, 255);
		const ImU32 ok_bg = IM_COL32(0x1E, 0x33, 0x2B, 255);

		const float card_w = 316.0f * s;
		const float pad_l = 13.0f * s, pad_r = 13.0f * s, pad_t = 11.0f * s, pad_b = 14.0f * s;
		const float tile = 30.0f * s, tile_gap = 11.0f * s;
		const float title_sz = 15.0f * s, content_sz = 13.5f * s;
		const float inner_w = card_w - pad_l - tile - tile_gap - pad_r;
		const float gap = 9.0f * s;
		const float round = 11.0f * s;
		// Viewport bottom-left, independent of the internal main panel rect.
		const float base_x = vp_pos.x + NOTIFY_PADDING_X * s;
		const float base_y = vp_pos.y + vp_size.y - NOTIFY_PADDING_Y * s;

		float cursor_y = base_y;
		for (int idx = static_cast<int>(notifications.size()) - 1; idx >= 0; --idx)
		{
			ImGuiToast* toast = &notifications[idx];
			const char* title = toast->get_title();
			if (!title || !title[0])
				title = toast->get_default_title();
			const char* content = toast->get_content();
			const bool has_title = title && title[0];
			const bool has_content = content && content[0];
			const ImVec2 cts = has_content
				? reg->CalcTextSizeA(content_sz, FLT_MAX, inner_w, content, nullptr)
				: ImVec2(0.0f, 0.0f);
			const float title_h = has_title ? title_sz * 1.35f : 0.0f;
			const float t_gap = (has_title && has_content) ? 3.0f * s : 0.0f;
			const float body_h = (tile > title_h + t_gap + (has_content ? cts.y : 0.0f)) ? tile : (title_h + t_gap + (has_content ? cts.y : 0.0f));
			const float card_h = pad_t + body_h + pad_b + 3.0f * s;
			const float card_y = cursor_y - card_h;
			if (card_y < vp_pos.y + 8.0f * s)
				break;
			const float opacity = toast->get_fade_percent();
			const ImVec2 pmin(base_x, card_y);
			const ImVec2 pmax(base_x + card_w, card_y + card_h);
			dl->AddRectFilled(pmin, pmax, ToastAlpha(card_bg, opacity), round);
			dl->AddRect(pmin, pmax, ToastAlpha(border, opacity), round, 0, 1.0f * s);

			ImU32 ico_fg = accent_light, ico_bg = accent_soft, bar = accent;
			const int type = toast->get_type();
			if (type == ImGuiToastType_Error)
			{
				ico_fg = danger;
				ico_bg = danger_bg;
				bar = danger;
			}
			else if (type == ImGuiToastType_Warning)
			{
				ico_fg = warn;
				ico_bg = warn_bg;
				bar = warn;
			}
			else if (type == ImGuiToastType_Success)
			{
				ico_fg = success;
				ico_bg = ok_bg;
				bar = success;
			}
			const ImVec2 tmin(pmin.x + pad_l, pmin.y + pad_t);
			const ImVec2 tmax(tmin.x + tile, tmin.y + tile);
			dl->AddRectFilled(tmin, tmax, ToastAlpha(ico_bg, opacity), 8.0f * s);
			const ImVec2 ic((tmin.x + tmax.x) * 0.5f, (tmin.y + tmax.y) * 0.5f);
			const ImU32 icc = ToastAlpha(ico_fg, opacity);
			if (notify_host::g_draw_icon)
			{
				const int icon_id = type == ImGuiToastType_Error ? notify_host::g_icon_error
				                  : type == ImGuiToastType_Warning ? notify_host::g_icon_warn
				                  : type == ImGuiToastType_Success ? notify_host::g_icon_success
				                                                   : notify_host::g_icon_info;
				notify_host::g_draw_icon(dl, icon_id, ic, 17.0f * s, icc);
			}
			else
			{
				// Clean lowercase 'i' info glyph (dot on top, stem below).
				dl->AddCircleFilled(ImVec2(ic.x, ic.y - 3.4f * s), 1.15f * s, icc, 8);
				dl->AddLine(ImVec2(ic.x, ic.y - 1.0f * s), ImVec2(ic.x, ic.y + 3.6f * s), icc, 1.8f * s);
			}
			const float tx = tmax.x + tile_gap;
			float ty = pmin.y + pad_t;
			if (has_title)
			{
				dl->AddText(font, title_sz, ImVec2(tx, ty), ToastAlpha(title_col, opacity), title);
				ty += title_h + t_gap;
			}
			if (has_content)
				dl->AddText(reg, content_sz, ImVec2(tx, ty), ToastAlpha(content_col, opacity), content, nullptr,
					inner_w);

			const float elapsed = static_cast<float>(toast->get_elapsed_time());
			const float total = static_cast<float>(toast->get_dismiss_time() + 2 * NOTIFY_FADE_IN_OUT_TIME);
			const float remain = 1.0f - elapsed / (total > 1.0f ? total : 1.0f);
			const float bar_w_raw = (card_w - 2.0f * s) * remain; const float bar_w = bar_w_raw > 0.0f ? bar_w_raw : 0.0f;
			if (bar_w > 0.5f)
				dl->AddRectFilled(ImVec2(pmin.x + 1.0f * s, pmax.y - 4.0f * s),
					ImVec2(pmin.x + 1.0f * s + bar_w, pmax.y - 1.0f * s), ToastAlpha(bar, opacity), 2.0f * s);
			cursor_y = card_y - gap;
		}
	}
}

#endif