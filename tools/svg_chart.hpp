// A minimal SVG chart writer for the experiment reports: line, scatter and
// bar series on linear or log axes. No dependencies, so reports build
// anywhere the code does, and GitHub renders the files inline.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace lobsim::chart {

struct Series {
  std::string name;
  std::vector<double> x, y;
  enum Style { Line, Points, Bars } style = Line;
  std::string color = "#2a6fdb";
  bool dashed = false;
};

struct Chart {
  std::string title, xlabel, ylabel;
  bool logx = false, logy = false;
  std::vector<Series> series;
  double width = 720, height = 360;
  bool zero_line = false;  // draw y = 0
};

namespace detail {

inline std::string fmt(double v) {
  char buf[32];
  const double a = std::abs(v);
  if (a != 0 && (a >= 1e5 || a < 1e-3)) {
    std::snprintf(buf, sizeof buf, "%.0e", v);
  } else if (a >= 100 || v == std::floor(v)) {
    std::snprintf(buf, sizeof buf, "%.0f", v);
  } else {
    std::snprintf(buf, sizeof buf, "%.2g", v);
  }
  return buf;
}

inline std::string esc(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '&') o += "&amp;";
    else o += c;
  }
  return o;
}

// "Nice" tick values covering [lo, hi].
inline std::vector<double> ticks(double lo, double hi, bool log) {
  std::vector<double> t;
  if (log) {
    for (double e = std::floor(lo); e <= std::ceil(hi) + 1e-9; e += 1) {
      if (e >= lo - 1e-9 && e <= hi + 1e-9) t.push_back(e);
    }
    return t;
  }
  const double span = hi - lo;
  const double raw = span / 5;
  const double mag = std::pow(10, std::floor(std::log10(raw)));
  double step = mag;
  for (double m : {1.0, 2.0, 2.5, 5.0, 10.0}) {
    step = m * mag;
    if (span / step <= 6) break;
  }
  for (double v = std::ceil(lo / step) * step; v <= hi + 1e-9 * span; v += step) t.push_back(std::abs(v) < 1e-12 * step ? 0 : v);
  return t;
}

}  // namespace detail

inline void write_svg(const Chart& c, const std::string& path) {
  const double ml = 64, mr = 16, mt = 36, mb = 48;
  const double pw = c.width - ml - mr, ph = c.height - mt - mb;
  auto tx = [&](double v) { return c.logx ? std::log10(v) : v; };
  auto ty = [&](double v) { return c.logy ? std::log10(v) : v; };

  double x0 = std::numeric_limits<double>::infinity(), x1 = -x0, y0 = x0, y1 = -x0;
  for (const auto& s : c.series) {
    for (std::size_t i = 0; i < s.x.size(); ++i) {
      if ((c.logx && s.x[i] <= 0) || (c.logy && s.y[i] <= 0) || !std::isfinite(s.y[i])) continue;
      x0 = std::min(x0, tx(s.x[i]));
      x1 = std::max(x1, tx(s.x[i]));
      y0 = std::min(y0, ty(s.y[i]));
      y1 = std::max(y1, ty(s.y[i]));
    }
    if (s.style == Series::Bars && !c.logy) {
      y0 = std::min(y0, 0.0);
      y1 = std::max(y1, 0.0);
    }
  }
  if (c.zero_line && !c.logy) {
    y0 = std::min(y0, 0.0);
    y1 = std::max(y1, 0.0);
  }
  if (x1 <= x0) x1 = x0 + 1;
  if (y1 <= y0) y1 = y0 + 1;
  const double padx = (x1 - x0) * 0.03, pady = (y1 - y0) * 0.06;
  x0 -= padx;
  x1 += padx;
  y0 -= pady;
  y1 += pady;
  auto px = [&](double v) { return ml + (tx(v) - x0) / (x1 - x0) * pw; };
  auto py = [&](double v) { return mt + ph - (ty(v) - y0) / (y1 - y0) * ph; };

  std::ostringstream o;
  o.precision(6);
  o << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" << c.width << "\" height=\"" << c.height
    << "\" viewBox=\"0 0 " << c.width << ' ' << c.height
    << "\" font-family=\"-apple-system,Segoe UI,Helvetica,Arial,sans-serif\" font-size=\"12\">\n"
    << "<rect width=\"100%\" height=\"100%\" fill=\"#ffffff\"/>\n"
    << "<text x=\"" << ml << "\" y=\"22\" font-size=\"14\" font-weight=\"600\" fill=\"#1a1a1a\">" << detail::esc(c.title)
    << "</text>\n";
  // Grid and tick labels.
  for (double t : detail::ticks(x0, x1, c.logx)) {
    const double X = ml + (t - x0) / (x1 - x0) * pw;
    o << "<line x1=\"" << X << "\" y1=\"" << mt << "\" x2=\"" << X << "\" y2=\"" << mt + ph
      << "\" stroke=\"#e6e6e6\"/>\n<text x=\"" << X << "\" y=\"" << mt + ph + 16
      << "\" text-anchor=\"middle\" fill=\"#555\">" << detail::fmt(c.logx ? std::pow(10, t) : t) << "</text>\n";
  }
  for (double t : detail::ticks(y0, y1, c.logy)) {
    const double Y = mt + ph - (t - y0) / (y1 - y0) * ph;
    o << "<line x1=\"" << ml << "\" y1=\"" << Y << "\" x2=\"" << ml + pw << "\" y2=\"" << Y
      << "\" stroke=\"#e6e6e6\"/>\n<text x=\"" << ml - 6 << "\" y=\"" << Y + 4
      << "\" text-anchor=\"end\" fill=\"#555\">" << detail::fmt(c.logy ? std::pow(10, t) : t) << "</text>\n";
  }
  o << "<rect x=\"" << ml << "\" y=\"" << mt << "\" width=\"" << pw << "\" height=\"" << ph
    << "\" fill=\"none\" stroke=\"#999\"/>\n";
  if (c.zero_line && !c.logy) {
    o << "<line x1=\"" << ml << "\" y1=\"" << py(0) << "\" x2=\"" << ml + pw << "\" y2=\"" << py(0)
      << "\" stroke=\"#666\"/>\n";
  }
  o << "<text x=\"" << ml + pw / 2 << "\" y=\"" << c.height - 10 << "\" text-anchor=\"middle\" fill=\"#333\">"
    << detail::esc(c.xlabel) << "</text>\n<text transform=\"translate(14," << mt + ph / 2
    << ") rotate(-90)\" text-anchor=\"middle\" fill=\"#333\">" << detail::esc(c.ylabel) << "</text>\n";

  // Series.
  double legend_x = ml + 10;
  for (const auto& s : c.series) {
    if (s.style == Series::Line) {
      o << "<polyline fill=\"none\" stroke=\"" << s.color << "\" stroke-width=\"1.5\""
        << (s.dashed ? " stroke-dasharray=\"5 4\"" : "") << " points=\"";
      for (std::size_t i = 0; i < s.x.size(); ++i) {
        if ((c.logx && s.x[i] <= 0) || (c.logy && s.y[i] <= 0)) continue;
        o << px(s.x[i]) << ',' << py(s.y[i]) << ' ';
      }
      o << "\"/>\n";
    } else if (s.style == Series::Points) {
      for (std::size_t i = 0; i < s.x.size(); ++i) {
        if ((c.logx && s.x[i] <= 0) || (c.logy && s.y[i] <= 0)) continue;
        o << "<circle cx=\"" << px(s.x[i]) << "\" cy=\"" << py(s.y[i]) << "\" r=\"3.5\" fill=\"" << s.color
          << "\"/>\n";
      }
    } else {
      const double bw = std::max(2.0, pw / static_cast<double>(std::max<std::size_t>(1, s.x.size())) * 0.6);
      for (std::size_t i = 0; i < s.x.size(); ++i) {
        const double top = py(std::max(0.0, s.y[i])), bottom = py(std::min(0.0, s.y[i]));
        o << "<rect x=\"" << px(s.x[i]) - bw / 2 << "\" y=\"" << top << "\" width=\"" << bw << "\" height=\""
          << std::max(0.5, bottom - top) << "\" fill=\"" << s.color << "\"/>\n";
      }
    }
    if (!s.name.empty()) {
      o << "<rect x=\"" << legend_x << "\" y=\"" << mt + 8 << "\" width=\"12\" height=\"4\" fill=\"" << s.color
        << "\"/>\n<text x=\"" << legend_x + 16 << "\" y=\"" << mt + 14 << "\" fill=\"#333\">" << detail::esc(s.name)
        << "</text>\n";
      legend_x += 24 + 7.0 * static_cast<double>(s.name.size());
    }
  }
  o << "</svg>\n";
  std::ofstream(path, std::ios::binary) << o.str();
}

}  // namespace lobsim::chart
