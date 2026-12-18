#include <catch2/catch.hpp>
#include <cstdlib>
#include <nlohmann/json.hpp>

#include "../src/osd_pos.hpp"

using json = nlohmann::ordered_json;

static OsdPos px(const char* text, bool vertical) { return OsdPos::parse(json(text), vertical); }

TEST_CASE("OsdPos: numbers keep their meaning", "[OsdPos]")
{
    REQUIRE(OsdPos::parse(json(10), false).screen(1920) == 10);
    REQUIRE(OsdPos::parse(json(-200), false).screen(1920) == 1720);
    REQUIRE(OsdPos::parse(json(-1), true).screen(720) == 719);
    REQUIRE(OsdPos::parse(json(0), true).screen(720) == 0);
    REQUIRE(OsdPos::parse(json(-200), false).anchor == OsdPos::FAR);
    REQUIRE(OsdPos::parse(json(12.0), false).screen(1920) == 12);
    REQUIRE(OsdPos::parse(json(-200), false).toJson<json>(false) == json(-200));
}

TEST_CASE("OsdPos: anchors", "[OsdPos]")
{
    REQUIRE(px("right-200", false).screen(1920) == 1720);
    REQUIRE(px("right-200", false).screen(1280) == 1080);
    REQUIRE(px("center", true).screen(1080) == 540);
    REQUIRE(px("center-70", true).screen(1080) == 470);
    REQUIRE(px("center-70", true).screen(720) == 290);
    REQUIRE(px("center+25", false).screen(1280) == 665);
    REQUIRE(px("top+10", true).screen(720) == 10);
    REQUIRE(px("bottom-40", true).screen(720) == 680);
    REQUIRE(px("left", false).screen(1920) == 0);
    REQUIRE(px(" right - 200 ", false).screen(1920) == 1720);   // spaces are fine

    SECTION("written back as they were") {
        REQUIRE(px("center-70", true).toJson<json>(true) == json("center-70"));
        REQUIRE(px("right-200", false).toJson<json>(false) == json("right-200"));
        REQUIRE(px("center", true).toJson<json>(true) == json("center"));
        REQUIRE(px("center+0", true).toJson<json>(true) == json("center"));
        REQUIRE(px("left+5", false).text(false) == "left+5");
    }
}

TEST_CASE("OsdPos: bad values are refused with a reason", "[OsdPos]")
{
    REQUIRE_THROWS_AS(px("top-10", false), std::invalid_argument);     // top is for y
    REQUIRE_THROWS_AS(px("right-200", true), std::invalid_argument);   // right is for x
    REQUIRE_THROWS_AS(px("middle", true), std::invalid_argument);
    REQUIRE_THROWS_AS(px("center-", true), std::invalid_argument);
    REQUIRE_THROWS_AS(px("center-7x", true), std::invalid_argument);
    REQUIRE_THROWS_AS(px("center--7", true), std::invalid_argument);
    REQUIRE_THROWS_AS(px("-200", false), std::invalid_argument);       // a number belongs unquoted
    REQUIRE_THROWS_AS(OsdPos::parse(json(true), false), std::invalid_argument);
    REQUIRE_THROWS_WITH(px("middle", true), "'middle' is not top, center or bottom");

    json w = {{"x", "nonsense"}};
    REQUIRE(OsdPos::parseOr(w, "x", false) == OsdPos());
    REQUIRE(OsdPos::parseOr(w, "y", true, OsdPos(7)) == OsdPos(7));
}

TEST_CASE("OsdPos: editor moves keep the anchor", "[OsdPos]")
{
    // moved to pixel 500 on a 1080 screen
    REQUIRE(px("center-70", true).at(500, 1080).text(true) == "center-40");
    REQUIRE(OsdPos(-200).at(1700, 1920).toJson<json>(false) == json(-220));
    REQUIRE(OsdPos(10).at(30, 1920).toJson<json>(false) == json(30));
    // a number keeps its edge: it stops at 0 / -1 instead of changing sign
    REQUIRE(OsdPos(-200).at(1925, 1920).toJson<json>(false) == json(-1));
    REQUIRE(OsdPos(10).at(-5, 1920).toJson<json>(false) == json(0));

    SECTION("switching the anchor keeps the pixel") {
        OsdPos c = OsdPos(-200).withAnchor(OsdPos::CENTER, 1920);
        REQUIRE(c.text(false) == "center+760");
        REQUIRE(c.screen(1920) == 1720);
        REQUIRE(c.withAnchor(OsdPos::FAR, 1920).toJson<json>(false) == json(-200));   // an edge: a number
        REQUIRE(px("bottom-40", true).withAnchor(OsdPos::NEAR, 720).toJson<json>(true) == json(680));
        REQUIRE(OsdPos(30).withAnchor(OsdPos::FAR, 1080).toJson<json>(true) == json(-1050));
    }
    SECTION("duplicates move away from their edge") {
        REQUIRE(OsdPos(-200).shifted(20).offset == -220);
        REQUIRE(OsdPos(10).shifted(20).offset == 30);
        REQUIRE(px("center-70", true).shifted(20).text(true) == "center-50");
        REQUIRE(px("bottom-40", true).shifted(20).text(true) == "bottom-60");
    }
}

TEST_CASE("OsdPos: the OSD size scales offsets from the anchor", "[OsdPos]")
{
    // large = 1.3: 200 px from the right edge become 260, the anchor stays put
    REQUIRE(OsdPos(-200).screen(1920, 1.3) == 1660);
    REQUIRE(OsdPos(10).screen(1920, 1.3) == 13);
    REQUIRE(px("right-200", false).screen(1920, 1.3) == 1660);
    REQUIRE(px("center-70", true).screen(1080, 1.3) == 449);
    REQUIRE(px("center-70", true).screen(1080, 0.8) == 484);
    REQUIRE(px("center", true).screen(720, 1.3) == 360);
    // moving under a scale stores layout pixels: back to the same screen pixel
    OsdPos m = px("center-70", true).at(400, 1080, 1.3);
    REQUIRE(m.text(true) == "center-108");
    REQUIRE(m.screen(1080, 1.3) == 400);
    REQUIRE(OsdPos(-200).at(1660, 1920, 1.3).toJson<json>(false) == json(-200));
    // another anchor: layout pixels can't hit every screen pixel at 1.3, so up to 1 px off
    REQUIRE(std::abs(OsdPos(-200).withAnchor(OsdPos::CENTER, 1920, 1.3).screen(1920, 1.3) - 1660) <= 1);
}
