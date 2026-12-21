/**
 * @file panel.cpp
 * @brief alchemy::LedPanel implementation.
 */

#include "alchemy/led/panel.h"

#include <cmath>

namespace alchemy {

/* ========================================================================= */
/*  Lifecycle                                                                 */
/* ========================================================================= */

void LedPanel::Init(ILedStrip& strip, const HardwareLayout& layout)
{
    strip_  = &strip;
    layout_ = &layout;
    Clear();
    Show();
}

void LedPanel::Clear()  { if (strip_) strip_->Clear(); }
void LedPanel::Show()   { if (strip_) strip_->Show();  }
bool LedPanel::Busy() const { return strip_ && strip_->Busy(); }

/* ========================================================================= */
/*  Raw chain access                                                          */
/* ========================================================================= */

void LedPanel::SetChain(uint16_t chain_index, const Rgb& c)
{
    if (strip_) strip_->SetPixel(chain_index, c.r, c.g, c.b);
}

/* ========================================================================= */
/*  Pot ring access                                                           */
/* ========================================================================= */

void LedPanel::SetRingByOffset(uint8_t pot_idx, uint8_t ring_offset, const Rgb& c)
{
    if (!strip_ || !layout_ || pot_idx >= layout_->num_pots)
        return;
    const LedRingLayout& r = layout_->rings[pot_idx];
    if (ring_offset >= r.led_count)
        return;
    strip_->SetPixel(r.chain_start + ring_offset, c.r, c.g, c.b);
}

uint8_t LedPanel::RingOffsetForHour(uint8_t pot_idx, float hour) const
{
    if (!layout_ || pot_idx >= layout_->num_pots)
        return 0;
    const LedRingLayout& r = layout_->rings[pot_idx];
    float  steps   = (hour - r.start_hour) / r.step_hours;
    int    rounded = static_cast<int>(std::lround(steps));
    int    wrapped = rounded % static_cast<int>(r.led_count);
    if (wrapped < 0)
        wrapped += static_cast<int>(r.led_count);
    return static_cast<uint8_t>(wrapped);
}

void LedPanel::SetRingByHour(uint8_t pot_idx, float hour, const Rgb& c)
{
    SetRingByOffset(pot_idx, RingOffsetForHour(pot_idx, hour), c);
}

void LedPanel::ClearRing(uint8_t pot_idx)
{
    if (!strip_ || !layout_ || pot_idx >= layout_->num_pots)
        return;
    const LedRingLayout& r = layout_->rings[pot_idx];
    for (uint8_t i = 0; i < r.led_count; i++)
        strip_->SetPixel(r.chain_start + i, 0, 0, 0);
}

/* ========================================================================= */
/*  Button accent LEDs                                                        */
/* ========================================================================= */

void LedPanel::SetButton(uint8_t btn_idx, ButtonLed which, const Rgb& c)
{
    if (!strip_ || !layout_ || btn_idx >= layout_->num_btns)
        return;
    const LedButtonLayout& b   = layout_->buttons[btn_idx];
    const uint16_t         idx = (which == ButtonLed::Top) ? b.top_chain : b.bottom_chain;
    strip_->SetPixel(idx, c.r, c.g, c.b);
}

void LedPanel::SetButtonPair(uint8_t btn_idx, const Rgb& c)
{
    SetButton(btn_idx, ButtonLed::Bottom, c);
    SetButton(btn_idx, ButtonLed::Top,    c);
}

/* ========================================================================= */
/*  Brightness                                                                */
/* ========================================================================= */

void LedPanel::SetBrightness(float k)
{
    if (k < 0.0f) k = 0.0f;
    else if (k > 1.0f) k = 1.0f;
    brightness_ = k;
}

LedPanel::Rgb LedPanel::ScaleGlobal(const Rgb& c) const
{
    return Scale(c, brightness_);
}

} // namespace alchemy
