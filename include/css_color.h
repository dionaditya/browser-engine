#pragma once
#include <string>

namespace nordwind {

// Parses any CSS colour a modern stylesheet can produce into sRGB components in
// [0,1] plus alpha. Handles #rgb/#rgba/#rrggbb/#rrggbbaa, rgb()/rgba(), hsl(),
// hwb(), lab()/lch(), oklab()/oklch(), color(srgb ...), color-mix(), and
// light-dark() (the light scheme wins: we always render the light theme).
//
// Returns false when the value is not a colour we understand ("transparent"
// returns true with a = 0).
bool css_color(const std::string& value, double& r, double& g, double& b, double& a);

// CSS named colours ("rebeccapurple", "dodgerblue", ...). Returns false when the
// name is unknown.
bool css_named_color(const std::string& name, double& r, double& g, double& b);

}  // namespace nordwind
