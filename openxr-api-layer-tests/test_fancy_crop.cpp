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

TEST_CASE("Automatic crop follows the full transparent aperture per calibrated eye and preserves density") {
    auto png=helmet();OpaqueTiles tiles;REQUIRE(tiles.build(png.data(),W,H));
    Rect uv{};REQUIRE(tiles.aperture(uv));
    // The nonopaque tiles and bilinear guard enclose the original opening.
    CHECK(uv.l<40.0/W);CHECK(uv.r>216.0/W);
    CHECK(uv.b<88.0/H);CHECK(uv.t>168.0/H);
    Quad q{0,-.025,-.25,.7,.7};
    for(double cant:{-.12,0.,.12}){
        Eye e{{.033,0,0},{0,std::sin(cant/2),0,std::cos(cant/2)}};
        Rect raw{-1.1,.9,-1.,1.};Rect norm{};
        REQUIRE(autoBounds(e,q,uv,raw,norm));
        CHECK(norm.r-norm.l<=1.);
        CHECK(norm.t-norm.b<.8);
        auto b=applyBounds(raw,norm);
        // Test ALL projected individually transparent pixel centers that
        // are inside the raw eye view. None can lie outside the auto crop.
        Quat inv{-e.q.x,-e.q.y,-e.q.z,e.q.w};
        for(int y=0;y<H;++y)for(int x=0;x<W;++x) {
            if(png[(y*W+x)*4+3]==255)continue;
            Vec v=rotate(inv,{q.x+((x+.5)/W-.5)*q.width-e.p.x,
                              q.y+(.5-(y+.5)/H)*q.height-e.p.y,q.z-e.p.z});
            double a=v.x/-v.z,d=v.y/-v.z;
            if(a>=raw.l&&a<=raw.r&&d>=raw.b&&d<=raw.t) {
                REQUIRE(a>=b.l-1e-9);REQUIRE(a<=b.r+1e-9);
                REQUIRE(d>=b.b-1e-9);REQUIRE(d<=b.t+1e-9);
            }
        }
        auto h=autoExtent(4590,norm.t-norm.b);
        CHECK(h>=4590*(norm.t-norm.b));CHECK(h<4590);
    }
    CHECK(autoExtent(4350,1.)==4350);
    CHECK(autoExtent(4350,.42)>=4350*.42);
    CHECK(autoExtent(0,.5)==0);
    Rect plan{};
    CHECK_FALSE(autoBounds({{0,0,0},{0,0,0,0}},q,uv,{-1,1,-1,1},plan));
    CHECK_FALSE(autoBounds({{0,0,0},{0,0,0,1}},{0,0,.1,.7,.7},uv,{-1,1,-1,1},plan));
    std::fill(png.begin(),png.end(),255);
    REQUIRE(tiles.build(png.data(),W,H)); CHECK_FALSE(tiles.aperture(uv));
}

TEST_CASE("Automatic crop repairs near-opaque exports but retains real visor transparency") {
    auto png=helmet();
    // Model an exported WebP with a solid shell at 252/253 and all
    // eight near-opaque levels, including transparent antialiasing.
    for(size_t i=0;i<png.size()/4;++i) {
        if(png[4*i+3]==255) png[4*i+3]=uint8_t(248+i%7);
        png[4*i]=71;png[4*i+1]=92;png[4*i+2]=114;
    }
    png[(87*W+120)*4+3]=247;
    auto original=png;
    OpaqueTiles tiles;Rect uv{};
    REQUIRE(tiles.build(png.data(),W,H));
    REQUIRE(tiles.aperture(uv));CHECK(uv.b==0);CHECK(uv.t==1);
    CHECK(normalizeNearOpaque(png.data(),W,H)>0);
    CHECK(normalizeNearOpaque(png.data(),W,H)==0);
    CHECK(normalizeNearOpaque(nullptr,W,H)==0);
    for(size_t i=0;i<png.size()/4;++i) {
        REQUIRE(png[4*i]==original[4*i]);
        REQUIRE(png[4*i+1]==original[4*i+1]);
        REQUIRE(png[4*i+2]==original[4*i+2]);
        const auto a=original[4*i+3];
        REQUIRE(png[4*i+3]==(a>=248?255:a));
    }
    REQUIRE(tiles.build(png.data(),W,H));REQUIRE(tiles.aperture(uv));
    CHECK(uv.b>0.25);CHECK(uv.t<0.75);
    CHECK(uv.b<87.0/H);CHECK(uv.t>168.0/H);
    CHECK(tiles.covers(.10,.12,.10,.12));
    CHECK_FALSE(tiles.covers(.47,.53,.47,.53));
    Rect norm{};REQUIRE(autoBounds({{0,0,0},{0,0,0,1}},
        {0,0,-.25,.7,.7},uv,{-1,1,-1,1},norm));
    CHECK(norm.t-norm.b<.60);
    CHECK(autoExtent(4590,norm.t-norm.b)<2754);
}
