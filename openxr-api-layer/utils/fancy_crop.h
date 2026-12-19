#pragma once

// Conservative flat-helmet visibility mask. Derived from Helmet3D's
// alpha coverage / rectangle-run / native triangle clipping approach.
// No graphics API or OpenXR dependency: the geometry is testable off-device.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <vector>

namespace openxr_api_layer::fancy {
struct Point { double x, y; };
struct Vec { double x, y, z; };
struct Quat { double x, y, z, w; };
struct Eye { Vec p; Quat q; };
struct Rect { double l, r, b, t; };
struct Quad { double x, y, z, width, height; };
struct Mesh { std::vector<Point> v; std::vector<uint32_t> ix; };
struct Plan { std::vector<Rect> hidden, visible; double hiddenFraction = 0; };

// Alpha exported by a lossy image conversion can be 252/253 rather
// than 255 across what is visually solid padding. In automatic mode only,
// snap the final eight alpha levels to genuinely opaque in the decoded
// texture itself. This keeps both the crop test and compositor consistent,
// while preserving all meaningful transparency and leaving files untouched.
inline uint64_t normalizeNearOpaque(uint8_t* rgba,int width,int height) {
    if(!rgba||width<=0||height<=0||width>16384||height>16384||
       uint64_t(width)*height>64ull*1024*1024)return 0;
    const size_t count=size_t(width)*height;
    uint64_t changed=0;
    for(size_t i=0;i<count;++i) {
        auto& a=rgba[4*i+3];
        if(a>=248&&a<255){a=255;++changed;}
    }
    return changed;
}

// One prefix sum of non-opaque 8x8 blocks, not a full image-sized
// integral image. False negatives are deliberate: alpha == 255 only.
class OpaqueTiles {
    static constexpr int tile = 8;
    int w = 0, h = 0, cols = 0, rows = 0;
    std::vector<uint32_t> prefix;
    int apertureLeft=0,apertureRight=0,apertureTop=0,apertureBottom=0;
public:
    void reset() { w = h = cols = rows = 0; prefix.clear(); apertureLeft=apertureRight=apertureTop=apertureBottom=0; }
    bool ready() const { return !prefix.empty(); }
    bool build(const uint8_t* rgba, int width, int height) {
        reset();
        if (!rgba || width <= 0 || height <= 0 || width > 16384 || height > 16384 ||
            uint64_t(width) * height > 64ull * 1024 * 1024) return false;
        w = width; h = height; cols = (w + tile - 1) / tile; rows = (h + tile - 1) / tile;
        apertureLeft=w;apertureTop=h;apertureRight=apertureBottom=0;
        const size_t stride = size_t(cols) + 1;
        prefix.assign(stride * (rows + 1), 0);
        for (int y = 0; y < rows; ++y) {
            uint32_t rowSum = 0;
            for (int x = 0; x < cols; ++x) {
                bool opaque = true;
                for (int py = y * tile; opaque && py < std::min(h, (y + 1) * tile); ++py)
                    for (int px = x * tile; px < std::min(w, (x + 1) * tile); ++px)
                        if (rgba[4ull * (size_t(py) * w + px) + 3] != 255) { opaque = false; break; }
                if(!opaque) {
                    apertureLeft=std::min(apertureLeft,x*tile);
                    apertureRight=std::max(apertureRight,std::min(w,(x+1)*tile));
                    apertureTop=std::min(apertureTop,y*tile);
                    apertureBottom=std::max(apertureBottom,std::min(h,(y+1)*tile));
                }
                rowSum += opaque ? 0u : 1u;
                prefix[(y + 1) * stride + x + 1] = prefix[y * stride + x + 1] + rowSum;
            }
        }
        return true;
    }

    // Bounding UV rectangle of every non-opaque tile; keep feathered edges,
    // pinholes and all distinct transparent regions. Include filter guard.
    bool aperture(Rect& uv) const {
        if(!ready()||apertureLeft>=apertureRight||apertureTop>=apertureBottom)return false;
        uv={double(std::max(0,apertureLeft-2))/w,double(std::min(w,apertureRight+2))/w,
            double(std::max(0,apertureTop-2))/h,double(std::min(h,apertureBottom+2))/h};
        return true;
    }
    bool covers(double u0, double u1, double v0, double v1) const {
        if (!ready() || !std::isfinite(u0) || !std::isfinite(u1) ||
            !std::isfinite(v0) || !std::isfinite(v1) ||
            u0 < 0 || v0 < 0 || u1 > 1 || v1 > 1 || u0 > u1 || v0 > v1) return false;
        // Entire bilinear footprint plus two extra texels; never sample beyond quad edges.
        const int x0 = int(std::floor(u0 * w - .5)) - 2;
        const int x1 = int(std::ceil(u1 * w - .5)) + 2;
        const int y0 = int(std::floor(v0 * h - .5)) - 2;
        const int y1 = int(std::ceil(v1 * h - .5)) + 2;
        if (x0 < 0 || y0 < 0 || x1 >= w || y1 >= h) return false;
        const int l = x0 / tile, r = x1 / tile + 1, b = y0 / tile, t = y1 / tile + 1;
        const size_t s = size_t(cols) + 1;
        return prefix[t*s+r] + prefix[b*s+l] == prefix[b*s+r] + prefix[t*s+l];
    }
};

inline bool finite(Vec v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
inline bool valid(Rect r) {
    return std::isfinite(r.l) && std::isfinite(r.r) && std::isfinite(r.b) &&
           std::isfinite(r.t) && r.l < r.r && r.b < r.t &&
           std::max({std::abs(r.l),std::abs(r.r),std::abs(r.b),std::abs(r.t)}) < 100;
}
inline Vec cross(Vec a, Vec b) { return {a.y*b.z-a.z*b.y, a.z*b.x-a.x*b.z, a.x*b.y-a.y*b.x}; }
inline Vec rotate(Quat q, Vec v) {
    Vec a{q.x,q.y,q.z}; auto c = cross(a,v);
    auto d = cross(a,c);
    return {v.x + 2*(q.w*c.x+d.x), v.y + 2*(q.w*c.y+d.y), v.z + 2*(q.w*c.z+d.z)};
}
inline bool normalize(Eye& e) {
    auto& q=e.q;
    double n=q.x*q.x+q.y*q.y+q.z*q.z+q.w*q.w;
    if (!finite(e.p) || !std::isfinite(n) || n < .99 || n > 1.01) return false;
    n=std::sqrt(n); q={q.x/n,q.y/n,q.z/n,q.w/n}; return true;
}
inline bool project(const Eye& e, const Quad& q, double x, double y, Point& p) {
    Vec d=rotate(e.q,{x,y,-1});
    if (!finite(d) || d.z >= -1e-6 || q.z >= e.p.z || q.width <= 0 || q.height <= 0) return false;
    double t=(q.z-e.p.z)/d.z;
    p={.5+(e.p.x+t*d.x-q.x)/q.width,.5-(e.p.y+t*d.y-q.y)/q.height};
    return std::isfinite(p.x) && std::isfinite(p.y);
}
// In auto mode the intended scene is the transparent helmet aperture,
// not any accidental view beyond the physical edges of the helmet quad.
// Project the alpha aperture box into each calibrated eye's tangent plane.
// All interior rays through the aperture are enclosed; irregular corners
// within the resulting rectangle are handled by the conservative mask.
inline bool autoBounds(Eye e,const Quad& q,const Rect& uv,Rect raw,Rect& normalized) {
    normalized={0,1,0,1};
    if(!normalize(e)||!valid(raw)||!valid(uv)||uv.l<0||uv.r>1||uv.b<0||uv.t>1||
       !finite({q.x,q.y,q.z})||!std::isfinite(q.width)||!std::isfinite(q.height)||
       q.width<=0||q.height<=0||q.z>=e.p.z)return false;
    Quat inv{-e.q.x,-e.q.y,-e.q.z,e.q.w};
    Rect box{1e30,-1e30,1e30,-1e30};
    for(double u:{uv.l,uv.r})for(double v:{uv.b,uv.t}){
        Vec world{q.x+(u-.5)*q.width-e.p.x,q.y+(.5-v)*q.height-e.p.y,q.z-e.p.z};
        Vec view=rotate(inv,world);
        if(!finite(view)||view.z>=-1e-5)return false;
        double x=view.x/-view.z,y=view.y/-view.z;
        box.l=std::min(box.l,x);box.r=std::max(box.r,x);
        box.b=std::min(box.b,y);box.t=std::max(box.t,y);
    }
    double dx=raw.r-raw.l,dy=raw.t-raw.b;
    // Keep 2% of the native tangent extent beyond each aperture edge
    // to allow filtering, minor calibration drift and compositor motion.
    constexpr double guard=.02;
    if(box.r<raw.l||box.l>raw.r||box.t<raw.b||box.b>raw.t)return false;
    Rect b{std::clamp((box.l-raw.l)/dx-guard,0.,1.),
           std::clamp((box.r-raw.l)/dx+guard,0.,1.),
           std::clamp((box.b-raw.b)/dy-guard,0.,1.),
           std::clamp((box.t-raw.b)/dy+guard,0.,1.)};
    // Never collapse an axis, nor trim the eye's forward ray. Expand only.
    auto expand=[](double& lo,double& hi,double center){
        lo=std::min(lo,std::clamp(center,0.,1.));hi=std::max(hi,std::clamp(center,0.,1.));
        if(hi-lo<.25){double mid=(lo+hi)*.5;lo=std::clamp(mid-.125,0.,.75);hi=lo+.25;}
    };
    expand(b.l,b.r,-raw.l/dx);expand(b.b,b.t,-raw.b/dy);
    if(!valid(b))return false;
    normalized=b;return true;
}

inline Rect applyBounds(Rect raw,Rect b){
    return {raw.l+(raw.r-raw.l)*b.l,raw.l+(raw.r-raw.l)*b.r,
            raw.b+(raw.t-raw.b)*b.b,raw.b+(raw.t-raw.b)*b.t};
}
inline uint32_t autoExtent(uint32_t original,double fraction){
    if(!original||!std::isfinite(fraction)||fraction<=0||fraction>=1)return original;
    // Round up, then cap at the recommendation, preserving pixel density.
    const uint64_t size=uint64_t(std::ceil(double(original)*fraction));
    return uint32_t(std::min<uint64_t>(original,std::max<uint64_t>(8,(size+7)&~uint64_t(7))));
}

inline bool covered(const Eye& e,const Quad& q,const OpaqueTiles& tiles,Rect r) {
    double u0=1e30,u1=-1e30,v0=1e30,v1=-1e30;
    // A planar perspective transform has extrema at corners when all
    // denominators maintain their sign. The axis-aligned UV box is conservative.
    for(double x:{r.l,r.r}) for(double y:{r.b,r.t}) {
        Point p{};
        if(!project(e,q,x,y,p)) return false;
        u0=std::min(u0,p.x);u1=std::max(u1,p.x);v0=std::min(v0,p.y);v1=std::max(v1,p.y);
    }
    return tiles.covers(u0,u1,v0,v1);
}

inline Plan build(Eye e,const Quad& q,const OpaqueTiles& tiles,Rect domain) {
    Plan p;
    if(!valid(domain)||!normalize(e)||!tiles.ready()||!finite({q.x,q.y,q.z})||
       !std::isfinite(q.width)||!std::isfinite(q.height)||q.width<=0||q.height<=0) return p;
    constexpr int grid=128;
    const double dx=(domain.r-domain.l)/grid,dy=(domain.t-domain.b)/grid;
    // Two full cells on all edges, plus texel guard above. Conservative
    // margin for filtering and small calibration differences; not a guarantee
    // against arbitrary compositor reprojection or runtime IPD changes.
    const double gx=2*dx,gy=2*dy;
    using Key=std::array<int,3>;
    std::map<Key,size_t> previous,current;
    unsigned count=0;
    for(int y=0;y<grid;++y) {
        current.clear();
        auto test=[&](int x) {
            return covered(e,q,tiles,{domain.l+x*dx-gx,domain.l+(x+1)*dx+gx,
                                      domain.b+y*dy-gy,domain.b+(y+1)*dy+gy});
        };
        int start=0;bool state=test(0);
        for(int x=1;x<=grid;++x) {
            bool next=x<grid?test(x):!state;
            if(x!=grid&&next==state) continue;
            auto& runs=state?p.hidden:p.visible;
            Key key{int(state),start,x};
            auto it=previous.find(key);
            if(it!=previous.end()) {
                runs[it->second].t=domain.b+(y+1)*dy;current.emplace(key,it->second);
            } else {
                current.emplace(key,runs.size());
                runs.push_back({domain.l+start*dx,domain.l+x*dx,domain.b+y*dy,domain.b+(y+1)*dy});
            }
            if(state)count+=x-start;
            start=x;state=next;
        }
        previous.swap(current);
    }
    p.hiddenFraction=double(count)/(grid*grid);
    // Do not alter native visible triangles outside the manual crop's
    // domain. This also keeps masks valid if an app uses the full raw FOV.
    p.visible.push_back({-100,domain.l,-100,100});
    p.visible.push_back({domain.r,100,-100,100});
    p.visible.push_back({domain.l,domain.r,-100,domain.b});
    p.visible.push_back({domain.l,domain.r,domain.t,100});
    return p;
}

inline double cross(Point a,Point b,Point c){return (b.x-a.x)*(c.y-a.y)-(b.y-a.y)*(c.x-a.x);}
inline bool valid(const Mesh& m) {
    if(m.ix.size()%3||m.v.size()>100000||m.ix.size()>300000) return false;
    for(auto p:m.v) if(!std::isfinite(p.x)||!std::isfinite(p.y)||std::abs(p.x)>100||std::abs(p.y)>100) return false;
    for(auto i:m.ix) if(i>=m.v.size()) return false;
    return true;
}
inline void polygon(Mesh& out,const std::vector<Point>& p) {
    if(p.size()<3) return;
    auto n=uint32_t(out.v.size()); bool added=false;
    for(size_t j=1;j+1<p.size();++j) {
        // Preserve native counter-clockwise triangle winding.
        auto c=cross(p[0],p[j],p[j+1]);
        if(std::abs(c)<1e-12)continue;
        if(!added){out.v.insert(out.v.end(),p.begin(),p.end());added=true;}
        if(c>0) out.ix.insert(out.ix.end(),{n,n+uint32_t(j),n+uint32_t(j+1)});
        else out.ix.insert(out.ix.end(),{n,n+uint32_t(j+1),n+uint32_t(j)});
    }
}
inline std::vector<Point> clip(std::vector<Point> p,const Rect& r) {
    for(int k=0;k<4&&!p.empty();++k) {
        std::vector<Point> out; double v=k==0?r.l:k==1?r.r:k==2?r.b:r.t;
        auto dist=[&](Point a) { double d=k<2?a.x:a.y;return k%2?v-d:d-v; };
        Point prev=p.back();double d=dist(prev);
        for(Point cur:p) {
            double e=dist(cur);
            if((d>=0)!=(e>=0)){double f=d/(d-e);out.push_back({prev.x+f*(cur.x-prev.x),prev.y+f*(cur.y-prev.y)});}
            if(e>=0)out.push_back(cur);
            prev=cur;d=e;
        }
        p=std::move(out);
    }
    return p;
}
inline Mesh intersect(const Mesh& m,const std::vector<Rect>& runs) {
    Mesh out;
    if(!valid(m)||runs.size()>20000)return {};
    // Bound malformed or enormous third-party masks before excessive CPU work.
    if(uint64_t(m.ix.size()/3)*runs.size()>4000000)return {};
    for(size_t j=0;j<m.ix.size();j+=3){
        Point a=m.v[m.ix[j]],b=m.v[m.ix[j+1]],c=m.v[m.ix[j+2]];
        Rect box{std::min({a.x,b.x,c.x}),std::max({a.x,b.x,c.x}),std::min({a.y,b.y,c.y}),std::max({a.y,b.y,c.y})};
        for(auto r:runs) {
            if(r.r<=box.l||r.l>=box.r||r.t<=box.b||r.b>=box.t)continue;
            polygon(out,clip({a,b,c},r));
            if(out.v.size()>100000||out.ix.size()>300000)return {};
        }
    }
    return out;
}
inline Mesh rectangle(Rect r) {
    Mesh m;if(valid(r))polygon(m,{{r.l,r.b},{r.r,r.b},{r.r,r.t},{r.l,r.t}});
    return m;
}
inline bool append(Mesh& a,const Mesh& b) {
    if(!valid(a)||!valid(b)||a.v.size()+b.v.size()>100000||a.ix.size()+b.ix.size()>300000)return false;
    auto n=uint32_t(a.v.size());a.v.insert(a.v.end(),b.v.begin(),b.v.end());
    for(auto i:b.ix)a.ix.push_back(n+i);
    return true;
}
} // namespace openxr_api_layer::fancy
