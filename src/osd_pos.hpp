#pragma once
/*
 * Where a widget sits on one axis of the screen: the layout's "x" or "y".
 *
 * Either a number, as always: >= 0 counts from the left / top edge, negative
 * from the right / bottom one (-1 = the last pixel). Or a string
 * "<anchor>[+N|-N]": the anchor is left, center or right for x and top, center
 * or bottom for y, plus an offset in pixels, e.g. "right-200" or "center-70".
 * A widget then keeps its place relative to that anchor on every screen size
 * ("right-200" is the same as -200; "center" has no number form).
 *
 * `scale` is the OSD size (osd.cpp, OsdSize): offsets are layout pixels at
 * medium, so on the screen they are offset * scale from the anchor.
 */
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <stdexcept>
#include <string>

struct OsdPos {
	enum Anchor { NEAR, CENTER, FAR };   // left / top, center, right / bottom

	Anchor anchor = NEAR;
	int offset = 0;                      // pixels from the anchor
	bool keyword = false;                // written as "<anchor>[+-N]" (else a number)

	OsdPos() = default;
	// The number form: negative counts from the far edge.
	OsdPos(int v) : anchor(v < 0 ? FAR : NEAR), offset(v) {}
	OsdPos(Anchor a, int off) : anchor(a), offset(off), keyword(true) {}

	bool operator==(const OsdPos& o) const {
		return anchor == o.anchor && offset == o.offset && keyword == o.keyword;
	}

	static const char* name(Anchor a, bool vertical) {
		switch (a) {
			case NEAR:   return vertical ? "top" : "left";
			case CENTER: return "center";
			default:     return vertical ? "bottom" : "right";
		}
	}

	static int anchorPx(Anchor a, int size) { return a == NEAR ? 0 : a == CENTER ? size / 2 : size; }

	// Where the offset counts from: a number from its edge.
	int base(int size) const { return keyword ? anchorPx(anchor, size) : anchor == FAR ? size : 0; }

	// The pixel on an axis `size` pixels long.
	int screen(int size, double scale = 1.0) const {
		if (size <= 0) return 0;
		if (!keyword && scale == 1.0) return (size + offset) % size;   // the number form, as it always was
		return base(size) + (int)std::lround(offset * scale);
	}

	// Same anchor and form, moved so the widget sits at pixel `px`. A number
	// keeps its sign (which says the edge), so it stops at 0 / -1.
	OsdPos at(int px, int size, double scale = 1.0) const {
		OsdPos p = *this;
		int off = (int)std::lround((px - base(size)) / scale);
		if (!keyword) p.offset = anchor == FAR ? std::min(off, -1) : std::max(off, 0);
		else          p.offset = off;
		return p;
	}

	// The same pixel counted from another anchor (the editor's Horizontal /
	// Vertical). Center needs the keyword; an edge gets the number form, which
	// says the same ("right-200" = -200).
	OsdPos withAnchor(Anchor a, int size, double scale = 1.0) const {
		int px = screen(size, scale);
		OsdPos p = *this;
		p.anchor = a;
		p.keyword = a == CENTER;
		return p.at(px, size, scale);
	}

	// `d` pixels further from the anchor's edge (toward the middle of the
	// screen; center: right / down), keeping anchor and form.
	OsdPos shifted(int d) const {
		OsdPos p = *this;
		p.offset += anchor == FAR ? -d : d;
		return p;
	}

	// As written to the layout: "right-200", "center", or a number as text.
	std::string text(bool vertical) const {
		if (!keyword) return std::to_string(offset);
		std::string s = name(anchor, vertical);
		if (offset > 0) s += "+" + std::to_string(offset);
		if (offset < 0) s += "-" + std::to_string(-(long long)offset);
		return s;
	}

	// The layout value (a JSON number or string).
	template <class Json>
	Json toJson(bool vertical) const {
		if (!keyword) return Json(offset);
		return Json(text(vertical));
	}

	// Parse a layout value; throws std::invalid_argument saying what is wrong.
	template <class Json>
	static OsdPos parse(const Json& v, bool vertical) {
		if (v.is_number()) return OsdPos(v.template get<int>());
		const char* words = vertical ? "top, center or bottom" : "left, center or right";
		if (!v.is_string())
			throw std::invalid_argument(std::string("must be a number or a string like \"") +
			                            (vertical ? "center-70" : "right-200") + "\"");
		std::string s;
		for (char c : v.template get<std::string>())
			if (!std::isspace((unsigned char)c)) s += c;
		size_t sign = s.find_first_of("+-");
		std::string word = s.substr(0, sign);
		OsdPos p(NEAR, 0);
		if (word == name(NEAR, vertical)) p.anchor = NEAR;
		else if (word == name(CENTER, vertical)) p.anchor = CENTER;
		else if (word == name(FAR, vertical)) p.anchor = FAR;
		else throw std::invalid_argument("'" + word + "' is not " + words);
		if (sign != std::string::npos) {
			std::string num = s.substr(sign + 1);
			bool digits = !num.empty() && std::all_of(num.begin(), num.end(),
			                                          [](char c) { return std::isdigit((unsigned char)c); });
			errno = 0;
			long n = digits ? std::strtol(num.c_str(), nullptr, 10) : 0;
			if (!digits || errno == ERANGE || n > 100000)
				throw std::invalid_argument("'" + s + "': expected " + word + "+N or " + word + "-N");
			p.offset = s[sign] == '-' ? -(int)n : (int)n;
		}
		return p;
	}

	// parse(), or `def` if the value is missing or invalid (for the editor,
	// which shows a widget's build error itself).
	template <class Json>
	static OsdPos parseOr(const Json& w, const char* key, bool vertical, OsdPos def = OsdPos()) {
		if (!w.is_object()) return def;
		auto it = w.find(key);
		if (it == w.end()) return def;
		try {
			return parse(*it, vertical);
		} catch (const std::invalid_argument&) {
			return def;
		}
	}
};
