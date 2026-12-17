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
		const float base = GetFontSize();
		if (!font || base <= 0.f)
			return;

		const float title_sz = base * 0.78f;
		const float content_sz = base * 0.90f;
		const float card_w = base * 18.0f;
		const float pad_x = base * 0.85f;
		const float pad_y = base * 0.62f;
		const float inner_w = card_w - pad_x * 2.0f;
		const float margin_left = base * 1.15f;
		const float margin_bottom = base * 1.15f;
		const float gap = base * 0.42f;
		const float round = base * 0.55f;

		float cursor_y = vp_size.y - margin_bottom;
		for (int idx = static_cast<int>(notifications.size()) - 1; idx >= 0; --idx)
		{
			ImGuiToast* toast = &notifications[idx];
			const char* title = toast->get_title();
			if (!title || !title[0])
				title = toast->get_default_title();
			const char* content = toast->get_content();
			const bool has_title = title && title[0];
			const bool has_content = content && content[0];
			const ImVec2 content_size = has_content
				? font->CalcTextSizeA(content_sz, FLT_MAX, inner_w, content, nullptr)
				: ImVec2(0.0f, 0.0f);
			const float title_h = has_title ? title_sz * 1.2f : 0.0f;
			const float title_gap = (has_title && has_content) ? base * 0.14f : 0.0f;
			const float card_h = pad_y * 2.0f + title_h + title_gap + (has_content ? content_size.y : 0.0f);
			const float card_x = margin_left;
			const float card_y = cursor_y - card_h;
			if (card_y < base * 0.8f)
				break;
			const float opacity = toast->get_fade_percent();
			const ImVec2 pmin(card_x, card_y);
			const ImVec2 pmax(card_x + card_w, card_y + card_h);
			dl->AddRectFilled(pmin, pmax, ToastAlpha(IM_COL32(12, 12, 12, 240), opacity), round);
			dl->AddRect(pmin, pmax, ToastAlpha(IM_COL32(39, 39, 39, 255), opacity), round, 0, 1.0f);
			float ty = card_y + pad_y;
			if (has_title)
			{
				dl->AddText(font, title_sz, ImVec2(card_x + pad_x, ty),
					ToastAlpha(IM_COL32(171, 171, 171, 255), opacity), title);
				ty += title_h + title_gap;
			}
			if (has_content)
			{
				dl->AddText(font, content_sz, ImVec2(card_x + pad_x, ty),
					ToastAlpha(IM_COL32(245, 245, 245, 255), opacity), content, nullptr, inner_w);
			}
			cursor_y = card_y - gap;
		}
	}
}

#endif