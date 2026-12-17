// imgui-notify by patrickcjk
// https://github.com/patrickcjk/imgui-notify

#ifndef IMGUI_NOTIFY
#define IMGUI_NOTIFY

#pragma once
#include <vector>
#include <string>
#include <chrono>
#include "../imgui.h"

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

	/// <summary>
	/// Render toasts, call at the end of your rendering!
	/// Draws Orion-themed dark monochrome cards directly on the foreground
	/// draw list so they do not inherit the default ImGui window theme.
	/// </summary>
	NOTIFY_INLINE void RenderNotifications()
	{
		const ImVec2 vp_size = GetMainViewport()->Size;
		notification_draw_lists.clear();
		if (notifications.empty())
			return;

		ImDrawList* dl = GetForegroundDrawList();
		notification_draw_lists.push_back(dl);

		ImFont* font = GetFont();
		const float base = GetFontSize();
		if (!font || base <= 0.f)
			return;

		const float title_sz = base * 0.80f;
		const float content_sz = base * 0.93f;
		const float card_w = base * 19.5f;
		const float pad_x = base * 0.95f;
		const float pad_top = base * 0.76f;
		const float pad_bottom = base * 0.78f;
		const float dot_r = base * 0.20f;
		const float dot_gap = base * 0.52f;
		const float text_x_off = pad_x + dot_r * 2.0f + dot_gap;
		const float inner_w = card_w - text_x_off - pad_x;
		const float row_h = title_sz * 1.25f;
		const float content_gap = base * 0.30f;
		const float progress_gap = base * 0.48f;
		const float progress_h = base * 0.17f;
		const float round = base * 0.70f;
		const float margin_right = base * 1.25f;
		const float margin_top = base * 1.05f;
		const float card_gap = base * 0.55f;

		float cursor_y = margin_top;
		for (size_t i = 0; i < notifications.size();)
		{
			ImGuiToast* current_toast = &notifications[i];
			if (current_toast->get_phase() == ImGuiToastPhase_Expired)
			{
				RemoveNotification(static_cast<int>(i));
				continue;
			}

			const char* title = current_toast->get_title();
			if (!title || !title[0])
				title = current_toast->get_default_title();
			const char* content = current_toast->get_content();
			const float opacity = current_toast->get_fade_percent();
			const bool has_content = content && content[0];
			const ImVec2 content_size =
				has_content ? font->CalcTextSizeA(content_sz, FLT_MAX, inner_w, content, nullptr) : ImVec2(0.0f, 0.0f);
			const float card_h = pad_top + row_h + (has_content ? content_gap + content_size.y : 0.0f) + progress_gap +
								 progress_h + pad_bottom;

			float card_x = vp_size.x - margin_right - card_w;
			if (card_x < base * 0.5f)
				card_x = base * 0.5f;
			// Smooth slide-in from the left (ease-out cubic) alongside the fade.
			{
				const uint64_t slide_elapsed = current_toast->get_elapsed_time();
				float t = slide_elapsed >= 200 ? 1.0f : static_cast<float>(slide_elapsed) / 200.0f;
				const float ease = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
				card_x -= base * 1.15f * (1.0f - ease);
			}
			const float card_y = cursor_y;
			const ImVec2 pmin(card_x, card_y);
			const ImVec2 pmax(card_x + card_w, card_y + card_h);

			dl->AddRectFilled(ImVec2(pmin.x, pmin.y + base * 0.16f), ImVec2(pmax.x, pmax.y + base * 0.16f),
							  ToastAlpha(IM_COL32(0, 0, 0, 110), opacity), round);
			dl->AddRectFilled(pmin, pmax, ToastAlpha(IM_COL32(17, 17, 20, 248), opacity), round);
			dl->AddRect(pmin, pmax, ToastAlpha(IM_COL32(56, 56, 62, 255), opacity), round, 0, 1.0f);

			ImU32 dot_color = IM_COL32(224, 226, 232, 255);
			switch (current_toast->get_type())
			{
			case ImGuiToastType_Success:
				dot_color = IM_COL32(86, 196, 124, 255);
				break;
			case ImGuiToastType_Warning:
				dot_color = IM_COL32(240, 190, 110, 255);
				break;
			case ImGuiToastType_Error:
				dot_color = IM_COL32(236, 112, 104, 255);
				break;
			case ImGuiToastType_Info:
			default:
				break;
			}

			const ImVec2 dot_pos(card_x + pad_x + dot_r, card_y + pad_top + row_h * 0.5f);
			dl->AddCircleFilled(dot_pos, dot_r * 1.7f, ToastAlpha(dot_color, opacity * 0.16f), 20);
			dl->AddCircleFilled(dot_pos, dot_r, ToastAlpha(dot_color, opacity), 20);

			if (title && title[0])
			{
				dl->AddText(font, title_sz, ImVec2(card_x + text_x_off, card_y + pad_top + (row_h - title_sz) * 0.5f),
							ToastAlpha(IM_COL32(154, 158, 168, 255), opacity), title);
			}
			if (has_content)
			{
				dl->AddText(font, content_sz, ImVec2(card_x + text_x_off, card_y + pad_top + row_h + content_gap),
							ToastAlpha(IM_COL32(240, 241, 244, 255), opacity), content, nullptr, inner_w);
			}

			const float track_x0 = card_x + pad_x;
			const float track_x1 = card_x + card_w - pad_x;
			const float track_w = track_x1 - track_x0;
			const float track_y = card_y + card_h - pad_bottom - progress_h;
			dl->AddRectFilled(ImVec2(track_x0, track_y), ImVec2(track_x1, track_y + progress_h),
							  ToastAlpha(IM_COL32(255, 255, 255, 22), opacity), progress_h * 0.5f);

			const uint64_t elapsed = current_toast->get_elapsed_time();
			const uint64_t life = static_cast<uint64_t>(NOTIFY_FADE_IN_OUT_TIME) +
								  static_cast<uint64_t>(current_toast->get_dismiss_time()) +
								  static_cast<uint64_t>(NOTIFY_FADE_IN_OUT_TIME);
			float frac = 1.0f;
			if (life > 0)
			{
				frac = 1.0f - static_cast<float>(elapsed) / static_cast<float>(life);
				if (frac < 0.f)
					frac = 0.f;
				if (frac > 1.f)
					frac = 1.f;
			}
			if (frac > 0.f && track_w > 0.f)
			{
				float draw_w = track_w * frac;
				if (draw_w < progress_h)
					draw_w = progress_h;
				if (draw_w > track_w)
					draw_w = track_w;
				dl->AddRectFilled(ImVec2(track_x0, track_y), ImVec2(track_x0 + draw_w, track_y + progress_h),
								  ToastAlpha(dot_color, opacity * 0.78f), progress_h * 0.5f);
			}

			cursor_y += card_h + card_gap;
			++i;
		}
	}
}

#endif