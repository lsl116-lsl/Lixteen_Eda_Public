#pragma once

#include <algorithm>
#include <wx/graphics.h>

namespace lixteen::wb
{
// Centre each contact in its half of a 200 mil wide header. Scale the label
// with the row pitch so even the last two-digit rows fit without crossing.
inline void DrawHeaderNumber(wxGraphicsContext& gc, const wxString& number,
                             double edge, double y, double pitch, bool left, size_t contacts)
{
    double width = 0, height = 0;
    gc.GetTextExtent(number, &width, &height);
    if (width <= 0 || height <= 0 || pitch <= 0)
        return;

    // A single size across both columns, including the 9/10 and 99/100 transitions.
    double columnWidth = 0, sampleHeight = 0;
    gc.GetTextExtent(contacts < 10 ? wxS("8") : contacts < 100 ? wxS("88") : wxS("888"),
                     &columnWidth, &sampleHeight);
    const double fit = std::min({pitch * 0.77 / std::max(width, columnWidth),
                                 pitch * 0.86 / std::max(height, sampleHeight), 2.0});
    gc.PushState();
    gc.Translate(edge + (left ? 0.5 : -0.5) * pitch, y);
    gc.Scale(fit, fit);
    gc.DrawText(number, -width * 0.5, -height * 0.5);
    gc.PopState();
}
} // namespace lixteen::wb
