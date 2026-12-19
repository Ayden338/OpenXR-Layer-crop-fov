#include <doctest/doctest.h>
#include <utils/fancy_crop.h>
#include <random>

using namespace openxr_api_layer::fancy;
namespace {
constexpr int W=256,H=256;
std::vector<uint8_t> helmet() {
    std::vector<uint8_t> p(W*H*4,255);
    for(int y=88;y<168;++y)for(int x=40;x<216;++x)p[(y*W+x)*4+3]=0;
    return p;
}
double area(const Mesh& m) {
    double a=0;for(size_t i=0;i<m.ix.size();i+=3)
        a+=std::abs(cross(m.v[m.ix[i]],m.v[m.ix[i+1]],m.v[m.ix[i+2]]))/2;
    return a;
}
}

TEST_CASE("Fancy Crop conservatively covers only fully opaque filtered helmet pixels") {
    auto png=helmet();
    OpaqueTiles t;
    REQUIRE(t.build(png.data(),W,H));
    CHECK(t.covers(.10,.12,.10,.12));
    CHECK_FALSE(t.covers(.47,.53,.47,.53));
    CHECK_FALSE(t.covers(.001,.02,.3,.4));

    // A single partially transparent texel prevents rejection of its entire tile.
    png[(24*W+24)*4+3]=254;
    REQUIRE(t.build(png.data(),W,H));
    CHECK_FALSE(t.covers(.093,.096,.093,.096));

    Quad q{0,0,-.25,.7,.7};
    // Independently verify actual projected UV and every bilinear neighbor,
    // not merely the rectangle builder's own coverage predicate.
    for(double cant:{-.12,0.,.12}) {
        Eye e{{.033,0,0},{0,std::sin(cant/2),0,std::cos(cant/2)}};
        Rect domain{-.95,.82,-.70,.65};
        auto p=build(e,q,t,domain);
        REQUIRE(p.hiddenFraction>0.1);
        CHECK(p.hiddenFraction<.95);
        std::mt19937 rng(134);
        std::uniform_real_distribution<double> unit(0,1);
        for(auto cell:p.hidden) for(int j=0;j<250;++j) {
            Point uv{};
            REQUIRE(project(e,q,cell.l+(cell.r-cell.l)*unit(rng),
                              cell.b+(cell.t-cell.b)*unit(rng),uv));
            int x=int(std::floor(uv.x*W-.5)),y=int(std::floor(uv.y*H-.5));
            REQUIRE(x>=0);REQUIRE(y>=0);REQUIRE(x+1<W);REQUIRE(y+1<H);
            for(int dy=0;dy<2;++dy)for(int dx=0;dx<2;++dx)
                REQUIRE(png[((y+dy)*W+x+dx)*4+3]==255);
        }
    }
}

TEST_CASE("Fancy Crop splits native visible mesh without deleting outside-domain pixels") {
    auto png=helmet();OpaqueTiles t;REQUIRE(t.build(png.data(),W,H));
    Eye e{{0,0,0},{0,0,0,1}};
    auto p=build(e,{0,0,-.25,.7,.7},t,{-.7,.7,-.6,.6});
    REQUIRE(p.hiddenFraction>0);
    auto native=rectangle({-1,1,-1,1});
    auto extra=intersect(native,p.hidden),kept=intersect(native,p.visible);
    REQUIRE(valid(extra));REQUIRE(valid(kept));
    CHECK(area(extra)>0);
    CHECK(area(extra)+area(kept)==doctest::Approx(area(native)).epsilon(1e-8));
    auto outside=rectangle({.75,.9,-.5,.5});
    CHECK(area(intersect(outside,p.hidden))==0);
    CHECK(area(intersect(outside,p.visible))==doctest::Approx(area(outside)).epsilon(1e-8));
}

TEST_CASE("Fancy Crop safely rejects malformed inputs and transparent or missing coverage") {
    OpaqueTiles t;std::vector<uint8_t> png(W*H*4,0);
    REQUIRE(t.build(png.data(),W,H));
    Eye e{{0,0,0},{0,0,0,1}};Quad q{0,0,-.25,.7,.7};
    CHECK(build(e,q,t,{-1,1,-1,1}).hidden.empty());
    CHECK(build(e,{0,0,.25,.7,.7},t,{-1,1,-1,1}).hidden.empty());
    CHECK(build(e,q,t,{1,-1,-1,1}).hidden.empty());
    CHECK_FALSE(t.build(nullptr,W,H));
    CHECK(build(e,q,t,{-1,1,-1,1}).hidden.empty());
    Mesh broken{{{0,0}},{0,1,2}};
    CHECK_FALSE(valid(broken));
    CHECK(intersect(broken,{{-1,1,-1,1}}).ix.empty());
}
