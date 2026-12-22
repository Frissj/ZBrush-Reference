#pragma once
#include <array>
#include <chrono>
#include "AutoFit.h"

// Gradient registration over the whole visible model. No object labels,
// landmarks, face regions, or assumed anatomy enter sampling or scoring.
namespace auto_fit_features {
struct Field {
    int w=0,h=0;
    double epsilon=1;
    double depthPixelStep=2;
    int erosion=10;
    int sampleStride=2;
    std::vector<double> image,dx,dy;
    std::vector<unsigned char> mask;
};
// Milliseconds since the last Lap, for stage timings in the log.
struct StageClock {
    std::chrono::steady_clock::time_point at=std::chrono::steady_clock::now();
    double Lap() {const auto now=std::chrono::steady_clock::now();const double ms=std::chrono::duration<double,std::milli>(now-at).count();at=now;return ms;}
};
inline std::vector<double> Blur(const std::vector<double>& a,int w,int h,double sigma=1) {
    const int radius=int(ceil(4*sigma)),count=2*radius+1;
    std::vector<double> kernel(count); double sum=0;
    for(int i=0;i<count;++i) { kernel[i]=exp(-0.5*(i-radius)*(i-radius)/(sigma*sigma)); sum+=kernel[i]; }
    for(double& k:kernel) k/=sum;
    std::vector<double> temp(a.size()),out(a.size());
    // Rows in parallel, each pixel summed in a local in the same order as
    // before (from 0, tap by tap), so the same values (build 485).
    concurrency::parallel_for(0,h,[&](int y) {
        for(int x=0;x<w;++x) {
            double sum=0;
            for(int i=0;i<count;++i) sum+=kernel[i]*a[y*w+std::clamp(x+i-radius,0,w-1)];
            temp[y*w+x]=sum;
        }
    });
    concurrency::parallel_for(0,h,[&](int y) {
        for(int x=0;x<w;++x) {
            double sum=0;
            for(int i=0;i<count;++i) sum+=kernel[i]*temp[std::clamp(y+i-radius,0,h-1)*w+x];
            out[y*w+x]=sum;
        }
    });
    return out;
}
inline void Gradients(Field& f,double sigma=1) {
    const auto smooth=Blur(f.image,f.w,f.h,sigma);
    f.dx.resize(smooth.size()); f.dy.resize(smooth.size());
    // Each pixel on its own: rows in parallel give the same values.
    concurrency::parallel_for(0,f.h,[&](int y) { for(int x=0;x<f.w;++x) {
        double gx=0,gy=0;
        for(int d=-1;d<=1;++d) {
            const double weight=d==0?2:1;
            gx+=weight*(smooth[std::clamp(y+d,0,f.h-1)*f.w+std::min(x+1,f.w-1)]-
                smooth[std::clamp(y+d,0,f.h-1)*f.w+std::max(x-1,0)]);
            gy+=weight*(smooth[std::min(y+1,f.h-1)*f.w+std::clamp(x+d,0,f.w-1)]-
                smooth[std::max(y-1,0)*f.w+std::clamp(x+d,0,f.w-1)]);
        }
        f.dx[y*f.w+x]=gx/8; f.dy[y*f.w+x]=gy/8;
    } });
}
inline void ShadeDepth(Field& f) {
    auto z=f.image;
    for(size_t i=0;i<z.size();++i) if(!f.mask[i]) z[i]=0;
    z=Blur(z,f.w,f.h,2/f.depthPixelStep);
    for(int y=0;y<f.h;++y) for(int x=0;x<f.w;++x) {
        const int i=y*f.w+x;
        const double gx=(z[y*f.w+std::min(x+1,f.w-1)]-z[y*f.w+std::max(x-1,0)])*.5;
        const double gy=(z[std::min(y+1,f.h-1)*f.w+x]-z[std::max(y-1,0)*f.w+x])*.5;
        const double nz=f.depthPixelStep;
        f.image[i]=f.mask[i]?std::clamp(100+160*(-.35*gx-.5*gy+.75*nz)/sqrt(gx*gx+gy*gy+nz*nz),0.0,255.0):210;
    }
}
struct Sample { double x,y,nx,ny,weight; };
inline std::vector<Sample> Samples(const Field& f,int percentile=85) {
    // Depth smoothing and image smoothing each have finite support. Erode
    // beyond their combined radius so a flat object does not gain artificial
    // "features" from filling the outside of its depth buffer with zero.
    // Eroding f.erosion times by the 4-neighbour cross keeps exactly the
    // pixels whose city-block distance to the nearest pixel outside the mask
    // (the image's surround counting as outside) is above f.erosion. Two
    // chamfer passes give that distance exactly (build 485: the passes it
    // replaces took about 3 ms a call, and Assess calls this twice).
    std::vector<int> depth(f.mask.size());
    for(int y=0;y<f.h;++y) for(int x=0;x<f.w;++x) {
        const int i=y*f.w+x;
        if(!f.mask[i]) { depth[i]=0; continue; }
        const int up=y?depth[i-f.w]:0,left=x?depth[i-1]:0;
        depth[i]=std::min(up,left)+1;
    }
    for(int y=f.h-1;y>=0;--y) for(int x=f.w-1;x>=0;--x) {
        const int i=y*f.w+x;
        if(!depth[i]) continue;
        const int down=y<f.h-1?depth[i+f.w]:0,right=x<f.w-1?depth[i+1]:0;
        depth[i]=std::min(depth[i],std::min(down,right)+1);
    }
    std::vector<unsigned char> interior(f.mask.size());
    for(size_t i=0;i<interior.size();++i) interior[i]=depth[i]>f.erosion;
    std::vector<double> magnitudes;
    for(int y=0;y<f.h;y+=f.sampleStride) for(int x=0;x<f.w;x+=f.sampleStride)
        if(interior[y*f.w+x]) magnitudes.push_back(std::hypot(f.dx[y*f.w+x],f.dy[y*f.w+x]));
    if(magnitudes.size()<80) return {};
    const size_t at=magnitudes.size()*percentile/100;
    std::nth_element(magnitudes.begin(),magnitudes.begin()+at,magnitudes.end());
    const double threshold=std::max(.15,magnitudes[at]);
    std::vector<Sample> out;
    for(int y=0;y<f.h;y+=f.sampleStride) for(int x=0;x<f.w;x+=f.sampleStride) {
        const int i=y*f.w+x;
        const double mag=std::hypot(f.dx[i],f.dy[i]);
        if(!interior[i] || mag<=threshold) continue;
        const double d=sqrt(mag*mag+f.epsilon*f.epsilon);
        out.push_back({double(x),double(y),f.dx[i]/d,f.dy[i]/d,std::min(mag*2/f.depthPixelStep,10.0)});
    }
    if(out.size()>4096) {
        std::vector<Sample> sample;
        for(size_t i=0;i<4096;++i) sample.push_back(out[i*out.size()/4096]);
        out.swap(sample);
    }
    double weight=0; for(auto p:out) weight+=p.weight;
    if(weight>0) for(auto& p:out) p.weight/=weight;
    return out;
}
inline double Pixel(const std::vector<double>& a,int w,int h,double x,double y) {
    if(x<0 || y<0 || x>=w-1 || y>=h-1) return 0;
    const int ix=int(x),iy=int(y); const double fx=x-ix,fy=y-iy;
    return (1-fy)*((1-fx)*a[iy*w+ix]+fx*a[iy*w+ix+1])+
        fy*((1-fx)*a[(iy+1)*w+ix]+fx*a[(iy+1)*w+ix+1]);
}
// Pixel for both gradient channels at once: the same arithmetic per channel,
// so the same values, with the position worked out once (build 485).
inline void Gradient(const Field& f,double x,double y,double& gx,double& gy) {
    if(x<0 || y<0 || x>=f.w-1 || y>=f.h-1) { gx=gy=0; return; }
    const int ix=int(x),iy=int(y); const double fx=x-ix,fy=y-iy;
    const size_t i0=size_t(iy)*f.w+ix,i1=i0+f.w;
    const double* a=f.dx.data(); const double* b=f.dy.data();
    gx=(1-fy)*((1-fx)*a[i0]+fx*a[i0+1])+fy*((1-fx)*a[i1]+fx*a[i1+1]);
    gy=(1-fy)*((1-fx)*b[i0]+fx*b[i0+1])+fy*((1-fx)*b[i1]+fx*b[i1+1]);
}
inline double Score(const Field& photo,const std::vector<Sample>& samples,const auto_fit::Fit& fit,size_t step=1,bool strength=false,bool chanceAdjusted=false) {
    const double c=cos(fit.angle),s=sin(fit.angle);
    double score=0,weight=0;
    for(size_t i=0;i<samples.size();i+=step) {
        const auto& p=samples[i];
        const double dx=p.x-fit.x,dy=p.y-fit.y;
        const double x=(c*dx+s*dy)/fit.scale+(photo.w-1)*.5;
        const double y=(-s*dx+c*dy)/fit.scale+(photo.h-1)*.5;
        double gx,gy; Gradient(photo,x,y,gx,gy);
        const double dot=p.nx*(c*gx-s*gy)+p.ny*(s*gx+c*gy);
        double similarity=dot*dot/(gx*gx+gy*gy+photo.epsilon*photo.epsilon);
        if(chanceAdjusted) similarity-=.5*(p.nx*p.nx+p.ny*p.ny)*(gx*gx+gy*gy)/(gx*gx+gy*gy+photo.epsilon*photo.epsilon);
        // As in the supplied registration script, give coherent strong
        // reference features more influence than weak texture/noise. The
        // scale factor expresses gradient strength in model coordinates.
        if(strength) similarity*=sqrt(std::hypot(gx,gy)/fit.scale);
        score+=p.weight*similarity;
        weight+=p.weight;
    }
    return weight>0?score/weight:0;
}
inline std::vector<Sample> BalancedSamples(const std::vector<Sample>& samples) {
    if(samples.empty()) return {};
    double x0=samples[0].x,x1=x0,y0=samples[0].y,y1=y0;
    for(const auto& p:samples) { x0=std::min(x0,p.x);x1=std::max(x1,p.x);y0=std::min(y0,p.y);y1=std::max(y1,p.y); }
    const double cx=(x0+x1)*.5,cy=(y0+y1)*.5;
    std::array<double,4> mass={}; std::array<int,4> count={};
    auto region=[&](const Sample& p) { return (p.x>cx?1:0)+(p.y>cy?2:0); };
    for(const auto& p:samples) { mass[region(p)]+=p.weight; ++count[region(p)]; }
    // Four spatial regions prevent one dense cluster of high-contrast marks
    // from deciding the turn. Keep sparse regions from amplifying noise.
    for(int n:count) if(n<8) return samples;
    auto balanced=samples; double total=0;
    for(auto& p:balanced) { p.weight/=std::max(.10,mass[region(p)]); total+=p.weight; }
    for(auto& p:balanced) p.weight/=total;
    return balanced;
}
struct Evidence {
    double score=0, gain=0, validationGain=0, coverage=0;
    double outlineGain=0, outlinePeak=0, featurePeak=0;
    int supportedRegions=0;
    bool reliable=false;
};
inline std::vector<Sample> OutlineSamples(const Field& model) {
    Field outline; outline.w=model.w;outline.h=model.h;
    outline.image.resize(model.mask.size());
    for(size_t i=0;i<model.mask.size();++i) outline.image[i]=model.mask[i]?1:0;
    Gradients(outline,1.5);
    std::vector<Sample> points;
    for(int y=2;y<model.h-2;++y) for(int x=2;x<model.w-2;++x) {
        const int i=y*model.w+x;
        if(!model.mask[i] || (model.mask[i-1] && model.mask[i+1] && model.mask[i-model.w] && model.mask[i+model.w])) continue;
        const double length=hypot(outline.dx[i],outline.dy[i]);
        if(length>1e-6) points.push_back({double(x),double(y),outline.dx[i]/length,outline.dy[i]/length,1});
    }
    for(auto& p:points) p.weight=1.0/points.size();
    return points;
}
inline double PeakSeparation(const Field& photo,const std::vector<Sample>& points,const auto_fit::Fit& fit,double distance) {
    double neighbours=0;
    for(int axis=0;axis<2;++axis) for(int sign:{-1,1}) {
        auto shifted=fit;
        (axis?shifted.y:shifted.x)+=sign*distance;
        neighbours+=Score(photo,points,shifted);
    }
    return Score(photo,points,fit)-neighbours*.25;
}
inline Evidence Assess(const Field& photo,const Field& model,const auto_fit::Fit& fit) {
    Evidence out;
    if(!std::isfinite(fit.scale) || fit.scale<=0 || !std::isfinite(fit.x) || !std::isfinite(fit.y) || !std::isfinite(fit.angle)) return out;
    const auto strong=Samples(model),validation=Samples(model,50);
    if(strong.empty() || validation.empty()) return out;
    std::vector<unsigned char> fitted(size_t(model.w)*model.h,0);
    for(const auto& p:strong) fitted[size_t(p.y)*model.w+size_t(p.x)]=1;
    double x0=model.w,y0=model.h,x1=0,y1=0;
    for(const auto& p:validation) {x0=std::min(x0,p.x);y0=std::min(y0,p.y);x1=std::max(x1,p.x);y1=std::max(y1,p.y);}
    const double c=cos(fit.angle),s=sin(fit.angle);
    double score=0,chance=0,total=0,visible=0,check=0,checkChance=0;
    std::array<double,4> regionGain={},regionChance={};
    std::array<int,4> count={};
    for(const auto& p:validation) {
        const double dx=p.x-fit.x,dy=p.y-fit.y;
        const double x=(c*dx+s*dy)/fit.scale+(photo.w-1)*.5;
        const double y=(-s*dx+c*dy)/fit.scale+(photo.h-1)*.5;
        total+=p.weight;
        if(x<1 || y<1 || x>=photo.w-2 || y>=photo.h-2) continue;
        visible+=p.weight;
        double gx,gy; Gradient(photo,x,y,gx,gy);
        const double denominator=gx*gx+gy*gy+photo.epsilon*photo.epsilon;
        const double dot=p.nx*(c*gx-s*gy)+p.ny*(s*gx+c*gy);
        const double actual=p.weight*dot*dot/denominator;
        // Unrelated gradient directions agree half the time in the squared
        // orientation score. Subtract that chance level, including both
        // images' gradient strength, rather than trust a raw score of 0.3.
        const double baseline=p.weight*.5*(p.nx*p.nx+p.ny*p.ny)*(gx*gx+gy*gy)/denominator;
        score+=actual;chance+=baseline;
        if(!fitted[size_t(p.y)*model.w+size_t(p.x)]) {
            check+=actual-baseline;checkChance+=baseline;
            const int region=(p.x>(x0+x1)*.5?1:0)+(p.y>(y0+y1)*.5?2:0);
            regionGain[region]+=actual-baseline;regionChance[region]+=baseline;++count[region];
        }
    }
    out.score=total>0?score/total:0;
    out.coverage=total>0?visible/total:0;
    out.gain=chance>1e-9?(score-chance)/chance:0;
    out.validationGain=checkChance>1e-9?check/checkChance:0;
    for(int i=0;i<4;++i) if(count[i]>=8 && regionChance[i]>1e-9 && regionGain[i]/regionChance[i]>.10) ++out.supportedRegions;
    out.reliable=out.coverage>.65 && out.gain>.15 && out.validationGain>.10 && out.supportedRegions>=3;
    // Texture and lighting can invalidate weak shading without invalidating
    // the object. In that case require a distinct peak in BOTH the interior
    // features and the independently sampled outline. Broad directional
    // texture can score well at many placements and must still fail.
    if(!out.reliable && out.coverage>.65 && out.gain>.15) {
        const auto outline=OutlineSamples(model);
        if(outline.size()>=60) {
            const double value=Score(photo,outline,fit);
            const double excess=Score(photo,outline,fit,1,false,true);
            out.outlineGain=excess/std::max(1e-9,value-excess);
            const double distance=std::max(4.0,hypot(x1-x0,y1-y0)*.04);
            out.outlinePeak=PeakSeparation(photo,outline,fit,distance);
            out.featurePeak=PeakSeparation(photo,strong,fit,distance);
            out.reliable=out.outlineGain>.20 && out.outlinePeak>.04 && out.featurePeak>.06;
        }
    }
    return out;
}
inline auto_fit::Fit RefineTurn(const Field& photo,const std::vector<Sample>& samples,const auto_fit::Fit& initial) {
    const auto balanced=BalancedSamples(samples);
    if(balanced.size()<32) return initial;
    // Hold scale and position after the joint fit. Otherwise the stronger
    // spatial balance can trade a translation error for a better angle.
    constexpr int steps=48;
    constexpr double radius=.02094395102393195; // 1.2 degrees
    const double spacing=2*radius/steps;
    std::array<double,steps+1> scores;
    auto score=[&](double angle) { auto f=initial; f.angle=angle; return Score(photo,balanced,f,1,true); };
    concurrency::parallel_for(0,steps+1,[&](int i) { scores[i]=score(initial.angle-radius+i*spacing); });
    const int peak=int(std::max_element(scores.begin(),scores.end())-scores.begin());
    // An optimum at the limit is evidence for another basin, not a fine
    // angular correction. Leave it to the full registration search.
    if(peak==0 || peak==steps || scores[peak]-scores[steps/2]<1e-6) return initial;
    double lo=initial.angle-radius+(peak-1)*spacing,hi=lo+2*spacing;
    constexpr double golden=.61803398874989485;
    double a=hi-golden*(hi-lo),b=lo+golden*(hi-lo),sa=score(a),sb=score(b);
    for(int i=0;i<28;++i) {
        if(sa>sb) { hi=b;b=a;sb=sa;a=hi-golden*(hi-lo);sa=score(a); }
        else { lo=a;a=b;sa=sb;b=lo+golden*(hi-lo);sb=score(b); }
    }
    auto result=initial; result.angle=sa>sb?a:b;
    return result;
}
template<class Objective>
inline auto_fit::Fit MinimizeLocal(const auto_fit::Fit& initial,Objective objective,double logRadius,double xyRadius,double angleRadius) {
    struct Vertex {std::array<double,4> p;double error;};
    const std::array<double,4> origin={log(initial.scale),initial.x,initial.y,initial.angle};
    auto fit=[&](const std::array<double,4>& p) {auto f=initial;f.scale=exp(p[0]);f.x=p[1];f.y=p[2];f.angle=p[3];return f;};
    auto vertex=[&](const std::array<double,4>& p) {
        if(fabs(p[0]-origin[0])>logRadius || fabs(p[1]-origin[1])>xyRadius || fabs(p[2]-origin[2])>xyRadius || fabs(p[3]-origin[3])>angleRadius)
            return Vertex{p,1e6};
        return Vertex{p,-objective(fit(p))};
    };
    const double delta[4]={.005,std::min(.75,xyRadius*.2),std::min(.75,xyRadius*.2),.00872664626};
    std::array<Vertex,5> simplex;simplex[0]=vertex(origin);
    for(int i=0;i<4;++i) {auto p=origin;p[i]+=delta[i];simplex[i+1]=vertex(p);}
    for(int iteration=0;iteration<400;++iteration) {
        std::sort(simplex.begin(),simplex.end(),[](const auto& a,const auto& b){return a.error<b.error;});
        double spread=0;
        for(int i=1;i<5;++i) for(int j=0;j<4;++j) spread=std::max(spread,fabs(simplex[i].p[j]-simplex[0].p[j])/delta[j]);
        if(spread<.001 && simplex[4].error-simplex[0].error<1e-8) break;
        std::array<double,4> centre={};
        for(int i=0;i<4;++i) for(int j=0;j<4;++j) centre[j]+=simplex[i].p[j]/4;
        auto point=[&](double factor) {auto p=centre;for(int j=0;j<4;++j) p[j]+=factor*(centre[j]-simplex[4].p[j]);return vertex(p);};
        const auto reflected=point(1);
        if(reflected.error<simplex[0].error) {const auto expanded=point(2);simplex[4]=expanded.error<reflected.error?expanded:reflected;}
        else if(reflected.error<simplex[3].error) simplex[4]=reflected;
        else {
            const auto contracted=point(reflected.error<simplex[4].error?.5:-.5);
            if(contracted.error<std::min(reflected.error,simplex[4].error)) simplex[4]=contracted;
            else for(int i=1;i<5;++i) {auto p=simplex[i].p;for(int j=0;j<4;++j) p[j]=(p[j]+simplex[0].p[j])*.5;simplex[i]=vertex(p);}
        }
    }
    const auto best=std::min_element(simplex.begin(),simplex.end(),[](const auto& a,const auto& b){return a.error<b.error;});
    return fit(best->p);
}
struct ProfileSample { Sample centre;std::array<double,9> gx,gy;double energy=0; };
inline std::vector<ProfileSample> Profiles(const Field& model,const std::vector<Sample>& samples,double radius) {
    std::vector<ProfileSample> out;out.reserve(samples.size());
    const double kernel[3]={.25,.5,.25};
    for(const auto& p:samples) {
        ProfileSample patch;patch.centre=p;
        for(int y=-1;y<=1;++y) for(int x=-1;x<=1;++x) {
            const int i=(y+1)*3+x+1;
            patch.gx[i]=Pixel(model.dx,model.w,model.h,p.x+x*radius,p.y+y*radius);
            patch.gy[i]=Pixel(model.dy,model.w,model.h,p.x+x*radius,p.y+y*radius);
            patch.energy+=kernel[x+1]*kernel[y+1]*(patch.gx[i]*patch.gx[i]+patch.gy[i]*patch.gy[i]);
        }
        out.push_back(patch);
    }
    return out;
}
inline double ProfileScore(const Field& photo,const std::vector<ProfileSample>& samples,const auto_fit::Fit& fit,double radius,double epsilon) {
    const double c=cos(fit.angle),s=sin(fit.angle),kernel[3]={.25,.5,.25};
    double score=0,total=0;
    for(const auto& p:samples) {
        double dot=0,energy=0;
        for(int y=-1;y<=1;++y) for(int x=-1;x<=1;++x) {
            const int i=(y+1)*3+x+1;const double weight=kernel[x+1]*kernel[y+1];
            const double dx=p.centre.x+x*radius-fit.x,dy=p.centre.y+y*radius-fit.y;
            const double u=(c*dx+s*dy)/fit.scale+(photo.w-1)*.5,v=(-s*dx+c*dy)/fit.scale+(photo.h-1)*.5;
            double gx,gy; Gradient(photo,u,v,gx,gy);
            dot+=weight*(p.gx[i]*(c*gx-s*gy)+p.gy[i]*(s*gx+c*gy));
            energy+=weight*(gx*gx+gy*gy);
        }
        // Correlate a complete local edge profile before removing polarity.
        // Pointwise squared gradients could match opposite sides of a crease
        // independently, rewarding a nearby, stronger but displaced edge.
        const double similarity=dot*dot/((p.energy+epsilon*epsilon)*(energy+photo.epsilon*photo.epsilon));
        score+=p.centre.weight*similarity*sqrt(sqrt(energy)/fit.scale);total+=p.centre.weight;
    }
    return total>0?score/total:0;
}
inline auto_fit::Fit RefineProfiles(const Field& photo,const Field& model,const auto_fit::Fit& initial) {
    auto samples=Samples(model,95);
    if(samples.size()<24) return initial;
    auto best=initial;
    std::vector<ProfileSample> profiles;
    double radius=0;
    auto validated=initial;double validation=-1e30,selectedRadius=0;
    for(int stage=0;stage<3;++stage) {
        // Three, two, then one smoothing radii: first keep an entire crease
        // together, then localise its edges without jumping to another line.
        radius=(6-2*stage)/model.depthPixelStep;
        profiles=Profiles(model,samples,radius);
        auto objective=[&](const auto_fit::Fit& f){return ProfileScore(photo,profiles,f,radius,model.epsilon);};
        if(stage==0) {
            std::array<auto_fit::Fit,3> starts;
            concurrency::parallel_for(0,3,[&](int i) {
                auto seed=initial;seed.angle+=(i-1)*3*3.141592653589793/180;
                starts[i]=MinimizeLocal(seed,objective,.08,8*initial.scale,5*3.141592653589793/180);
            });
            best=*std::max_element(starts.begin(),starts.end(),[&](const auto& a,const auto& b){return objective(a)<objective(b);});
        } else best=MinimizeLocal(best,objective,.04,4*best.scale,1.2*3.141592653589793/180);
        const auto evidence=Assess(photo,model,best);
        if(evidence.reliable && evidence.validationGain>validation) {
            validated=best;validation=evidence.validationGain;selectedRadius=radius;
        }
    }
    if(selectedRadius<=0) return initial;
    // Stop at the resolution supported by weaker features, rather than
    // force a still finer profile onto a different nearby line.
    best=validated;radius=selectedRadius;profiles=Profiles(model,samples,radius);
    // Combine contrast-weighted and spatially balanced angular estimates;
    // neither one cluster of marks nor a weak region decides the whole turn.
    const auto balanced=BalancedSamples(samples);
    for(size_t i=0;i<profiles.size();++i) profiles[i].centre.weight=balanced[i].weight;
    double angle=best.angle,score=ProfileScore(photo,profiles,best,radius,model.epsilon);int peak=48;
    // Scored in parallel, then taken in order as before (build 485).
    std::array<double,97> sweep;
    concurrency::parallel_for(0,97,[&](int i) {
        auto f=best;f.angle+=(i-48)*.025*3.141592653589793/180;
        sweep[i]=ProfileScore(photo,profiles,f,radius,model.epsilon);
    });
    for(int i=0;i<=96;++i) {
        auto f=best;f.angle+=(i-48)*.025*3.141592653589793/180;
        if(sweep[i]>score) {score=sweep[i];angle=f.angle;peak=i;}
    }
    if(peak>0 && peak<96) {
        const double spacing=.025*3.141592653589793/180,golden=.61803398874989485;
        double lo=angle-spacing,hi=angle+spacing;
        auto angularScore=[&](double a){auto f=best;f.angle=a;return ProfileScore(photo,profiles,f,radius,model.epsilon);};
        double a=hi-golden*(hi-lo),b=lo+golden*(hi-lo),sa=angularScore(a),sb=angularScore(b);
        for(int i=0;i<20;++i) {
            if(sa>sb) {hi=b;b=a;sb=sa;a=hi-golden*(hi-lo);sa=angularScore(a);}
            else {lo=a;a=b;sa=sb;b=lo+golden*(hi-lo);sb=angularScore(b);}
        }
        best.angle=(best.angle+(sa>sb?a:b))*.5;
    }
    const auto before=Assess(photo,model,initial),after=Assess(photo,model,best);
    if(!after.reliable || after.validationGain<before.validationGain-.03) return initial;
    best.error=1-Score(photo,Samples(model),best);
    return best;
}
inline Field Reduce(const Field& source) {
    Field out;
    out.w=(source.w+1)/2; out.h=(source.h+1)/2;
    out.epsilon=source.epsilon*2; out.depthPixelStep=source.depthPixelStep*2;
    out.erosion=(source.erosion+1)/2;
    out.sampleStride=source.sampleStride;
    const auto smooth=Blur(source.image,source.w,source.h,1);
    out.image.resize(size_t(out.w)*out.h);
    if(!source.mask.empty()) out.mask.resize(out.image.size());
    for(int y=0;y<out.h;++y) for(int x=0;x<out.w;++x) {
        const int x0=std::min(2*x,source.w-1),x1=std::min(x0+1,source.w-1);
        const int y0=std::min(2*y,source.h-1),y1=std::min(y0+1,source.h-1);
        const size_t i=size_t(y)*out.w+x;
        out.image[i]=(smooth[y0*source.w+x0]+smooth[y0*source.w+x1]+smooth[y1*source.w+x0]+smooth[y1*source.w+x1])*.25;
        if(!out.mask.empty()) out.mask[i]=source.mask[y0*source.w+x0] && source.mask[y0*source.w+x1] &&
            source.mask[y1*source.w+x0] && source.mask[y1*source.w+x1];
    }
    Gradients(out);
    return out;
}
inline auto_fit::Fit TransferFit(const auto_fit::Fit& source,const Field& fromPhoto,const Field& toPhoto,double ratio) {
    auto out=source;
    // Padding an odd image shifts its centre by half a pixel. The fit maps
    // photo centres, so changing only its model x/y would introduce drift.
    const double dx=(toPhoto.w-ratio*fromPhoto.w)*.5,dy=(toPhoto.h-ratio*fromPhoto.h)*.5;
    const double c=cos(source.angle),s=sin(source.angle);
    out.x=ratio*(source.x+.5)-.5+source.scale*(c*dx-s*dy);
    out.y=ratio*(source.y+.5)-.5+source.scale*(s*dx+c*dy);
    return out;
}
inline std::vector<auto_fit::Fit> PyramidSeeds(const Field& photo,const Field& model,const auto_fit::Fit& initial) {
    std::vector<Field> photos={photo},models={model};
    while(std::max({photos.back().w,photos.back().h,models.back().w,models.back().h})>128 &&
        std::min({photos.back().w,photos.back().h,models.back().w,models.back().h})>=48 && photos.size()<4) {
        photos.push_back(Reduce(photos.back())); models.push_back(Reduce(models.back()));
    }
    size_t level=models.size()-1;
    auto samples=Samples(models[level],60);
    while(level>0 && samples.size()<32) samples=Samples(models[--level],60);
    if(samples.size()<32 || level==0) return {};
    samples=BalancedSamples(samples);
    auto bounds=[](const std::vector<Sample>& points) {
        std::array<double,4> b={points[0].x,points[0].y,points[0].x,points[0].y};
        for(const auto& p:points) { b[0]=std::min(b[0],p.x);b[1]=std::min(b[1],p.y);b[2]=std::max(b[2],p.x);b[3]=std::max(b[3],p.y); }
        return b;
    };
    const auto box=bounds(samples);
    double span=std::hypot(box[2]-box[0],box[3]-box[1]);
    auto evaluate=[&](std::vector<auto_fit::Fit>& candidates) {
        const size_t stride=std::max(size_t(1),samples.size()/256);
        concurrency::parallel_for(size_t(0),candidates.size(),[&](size_t i) {
            candidates[i].error=1-Score(photos[level],samples,candidates[i],stride,false,true);
        });
        std::stable_sort(candidates.begin(),candidates.end(),[](const auto& a,const auto& b) {return a.error<b.error;});
    };
    auto select=[&](const std::vector<auto_fit::Fit>& candidates,double distance,double angle,double scale) {
        std::vector<auto_fit::Fit> selected;
        for(const auto& f:candidates) {
            bool distinct=true;
            for(const auto& p:selected) if(std::hypot(f.x-p.x,f.y-p.y)<distance &&
                std::abs(std::remainder(f.angle-p.angle,2*3.141592653589793))<angle && std::abs(log(f.scale/p.scale))<scale) distinct=false;
            if(distinct) selected.push_back(f);
            if(selected.size()==12) break;
        }
        return selected;
    };
    const double factor=double(1u<<level);
    auto seed=TransferFit(initial,photo,photos[level],1/factor);
    std::vector<auto_fit::Fit> candidates={seed};
    // Search around the observed model as well as the current placement.
    // A badly moved/sized reference must not define the only search window.
    const double geometryScale=span/std::hypot(double(photos[level].w),double(photos[level].h));
    for(double base:{seed.scale,geometryScale})
        for(int z=-10;z<=10;++z) for(int a=-12;a<12;++a)
            for(int y=-6;y<=6;++y) for(int x=-6;x<=6;++x) {
                auto f=seed; f.scale=base*exp(z*.14);f.angle+=a*3.141592653589793/12;
                f.x=(box[0]+box[2])*.5+x*span*.07;f.y=(box[1]+box[3])*.5+y*span*.07;
                candidates.push_back(f);
            }
    evaluate(candidates);
    auto seeds=select(candidates,span*.10,.40,.25);
    for(;;) {
        // Refine at each resolution before doubling coordinates. Half-pixel
        // centres are carried exactly, including odd image dimensions.
        for(int pass=0;pass<3;++pass) {
            const double step=std::pow(.4,pass);
            // Refine each basin independently. Globally taking the best
            // neighbouring grid points would fill every slot with tiny
            // variations of one early favourite and lose the alternatives.
            // The basins are independent, so they are refined in parallel
            // (build 485), each with its own candidate list: same results.
            concurrency::parallel_for(size_t(0),seeds.size(),[&](size_t s) {
                auto& centre=seeds[s];
                std::vector<auto_fit::Fit> local;
                local.reserve(625);
                for(int z=-2;z<=2;++z) for(int a=-2;a<=2;++a)
                    for(int y=-2;y<=2;++y) for(int x=-2;x<=2;++x) {
                        auto f=centre;f.scale*=exp(z*.04*step);f.angle+=a*.065449847*step;
                        f.x+=x*span*.02*step;f.y+=y*span*.02*step;local.push_back(f);
                    }
                evaluate(local);centre=local.front();
            });
        }
        if(level==0) return seeds;
        --level;
        for(auto& f:seeds) f=TransferFit(f,photos[level+1],photos[level],2);
        samples=Samples(models[level],level?60:50);
        if(samples.size()<32) return {};
        samples=BalancedSamples(samples);
        const auto b=bounds(samples);span=std::hypot(b[2]-b[0],b[3]-b[1]);
    }
}
struct Basin {auto_fit::Fit fit; double score=0; Evidence evidence;};
// ms: Search's stage times (pyramid, coarse grid, basins, passes, simplex,
// turn, outline recovery, profiles, start check), for the log.
struct RefinementTrace {auto_fit::Fit before,after; std::vector<Basin> basins; std::array<double,9> ms={};};
inline auto_fit::Fit RecoverOutlineMatch(const Field& photo,const Field& model,const auto_fit::Fit& initial,const auto_fit::Fit& rejected) {
    const auto samples=Samples(model),outline=OutlineSamples(model);
    if(samples.size()<60 || outline.size()<60) return rejected;
    double x0=model.w,y0=model.h,x1=0,y1=0;
    for(const auto& p:samples) {x0=std::min(x0,p.x);y0=std::min(y0,p.y);x1=std::max(x1,p.x);y1=std::max(y1,p.y);}
    const double span=hypot(x1-x0,y1-y0);
    const double geometryScale=span/hypot(double(photo.w),double(photo.h));
    const double angleOrigin=round(initial.angle/.523598775598)*.523598775598;
    std::vector<auto_fit::Fit> candidates;
    // Preserve the approximate image orientation in a search based on the
    // observed object size. Quantised starting angles keep repeating Auto
    // Fit independent of the previous result's precise scale and turn.
    for(int z=-10;z<=10;++z) for(int a=-4;a<=4;++a)
        for(int y=-8;y<=8;++y) for(int x=-8;x<=8;++x) {
            auto f=initial;f.scale=geometryScale*exp(z*.06);f.angle=angleOrigin+a*.130899694;
            f.x=(x0+x1)*.5+x*span*.025;f.y=(y0+y1)*.5+y*span*.025;
            candidates.push_back(f);
        }
    concurrency::parallel_for(size_t(0),candidates.size(),[&](size_t i) {candidates[i].error=1-Score(photo,samples,candidates[i],4);});
    std::stable_sort(candidates.begin(),candidates.end(),[](const auto& a,const auto& b){return a.error<b.error;});
    std::vector<auto_fit::Fit> seeds;
    for(const auto& f:candidates) {
        bool distinct=true;
        for(const auto& p:seeds) if(hypot(f.x-p.x,f.y-p.y)<span*.025 && fabs(log(f.scale/p.scale))<.10 && fabs(f.angle-p.angle)<.15) distinct=false;
        if(distinct) seeds.push_back(f);
        if(seeds.size()==16) break;
    }
    auto best=rejected;double bestScore=-1;
    auto objective=[&](const auto_fit::Fit& f){return Score(photo,samples,f)+.5*Score(photo,outline,f);};
    // Each seed is refined on its own thread (build 485: one after another
    // this took 420-550 ms); the best is then chosen in seed order exactly as
    // before, so the result is the same.
    struct Refined {auto_fit::Fit fit; bool reliable=false; double value=0;};
    std::vector<Refined> refined(seeds.size());
    concurrency::parallel_for(size_t(0),seeds.size(),[&](size_t i) {
        const auto f=MinimizeLocal(seeds[i],objective,.12,span*.035,.13);
        refined[i].fit=f;
        refined[i].reliable=Assess(photo,model,f).reliable;
        if(refined[i].reliable) refined[i].value=objective(f);
    });
    for(const auto& r:refined) {
        if(!r.reliable) continue;
        if(r.value>bestScore) {best=r.fit;bestScore=r.value;}
    }
    best.error=1-Score(photo,samples,best);
    return best;
}
inline auto_fit::Fit Search(const Field& photo,const Field& model,const auto_fit::Fit& initial,RefinementTrace* trace=nullptr) {
    if(trace) *trace={initial,initial};
    const auto samples=Samples(model);
    auto_fit::Fit failure=initial; failure.error=1;
    if(samples.size()<60) return failure;
    int x0=model.w,y0=model.h,x1=0,y1=0;
    for(const auto& p:samples) { x0=std::min(x0,int(p.x));y0=std::min(y0,int(p.y));x1=std::max(x1,int(p.x));y1=std::max(y1,int(p.y)); }
    const double span=std::hypot(double(x1-x0),double(y1-y0));
    auto evaluate = [&](std::vector<auto_fit::Fit>& candidates,size_t stride) {
        concurrency::parallel_for(size_t(0),candidates.size(),[&](size_t i) {
            candidates[i].error=1-Score(photo,samples,candidates[i],stride);
        });
        std::stable_sort(candidates.begin(),candidates.end(),[](const auto& a,const auto& b) { return a.error<b.error; });
    };
    StageClock clock;
    std::array<double,9> ms={};
    std::vector<auto_fit::Fit> coarse;
    coarse.push_back(initial);
    const auto pyramid=PyramidSeeds(photo,model,initial);
    ms[0]=clock.Lap();
    coarse.insert(coarse.end(),pyramid.begin(),pyramid.end());
    // Fifteen-degree coverage keeps a small, strongly rotated object in
    // the correct basin before the continuous refinement takes over.
    for(int scale=-6;scale<=6;++scale) for(int a=-12;a<12;++a)
        for(int y=-7;y<=7;++y) for(int x=-7;x<=7;++x) {
            auto f=initial; f.scale*=exp(scale*.08); f.angle+=a*3.141592653589793/12;
            f.x+=x*span*.04; f.y+=y*span*.04; coarse.push_back(f);
        }
    evaluate(coarse,4);
    std::vector<auto_fit::Fit> seeds;
    for(const auto& f:coarse) {
        bool distinct=true;
        for(const auto& s:seeds)
            if(std::hypot(f.x-s.x,f.y-s.y)<span*.045 && std::abs(log(f.scale/s.scale))<.15 &&
                std::abs(std::remainder(f.angle-s.angle,2*3.141592653589793))<.35) distinct=false;
        if(distinct) seeds.push_back(f);
        if(seeds.size()==12) break;
    }
    ms[1]=clock.Lap();
    if(trace) {
        // Each coarse basin refined on its own, with its evidence: the
        // caller accepts evidence only when it is distinct from these.
        trace->basins.resize(seeds.size());
        concurrency::parallel_for(size_t(0),seeds.size(),[&](size_t i) {
            auto objective=[&](const auto_fit::Fit& f){return Score(photo,samples,f);};
            auto f=MinimizeLocal(seeds[i],objective,.12,span*.035,.13);
            trace->basins[i]={f,Score(photo,samples,f),Assess(photo,model,f)};
        });
    }
    ms[2]=clock.Lap();
    auto_fit::Fit best=failure;
    for(int pass=0;pass<6;++pass) {
        std::vector<auto_fit::Fit> candidates;
        const double step=std::pow(.45,pass);
        for(auto centre:seeds) for(int z=-2;z<=2;++z) for(int a=-2;a<=2;++a)
            for(int y=-2;y<=2;++y) for(int x=-2;x<=2;++x) {
                auto f=centre; f.scale*=exp(z*.045*step); f.angle+=a*.130899694*step;
                f.x+=x*span*.025*step; f.y+=y*span*.025*step; candidates.push_back(f);
            }
        evaluate(candidates,pass<2?2:1);
        best=candidates.front(); seeds.clear();
        for(const auto& f:candidates) {
            bool distinct=true;
            for(const auto& s:seeds)
                if(std::hypot(f.x-s.x,f.y-s.y)<span*.018*step && std::abs(log(f.scale/s.scale))<.05*step &&
                    std::abs(std::remainder(f.angle-s.angle,2*3.141592653589793))<.12*step) distinct=false;
            if(distinct) seeds.push_back(f);
            if(seeds.size()==12) break;
        }
    }
    // A covered high-contrast patch can win the strongest-edge objective
    // while contradicting the rest of the object. Keep the pyramid's
    // broader evidence as a second hypothesis, and switch basins only for
    // a material improvement across those weaker, distributed features.
    const auto broad=Samples(model,50);
    double agreement=Score(photo,broad,best);
    auto supported=best;
    for(auto candidate:pyramid) {
        const double value=Score(photo,broad,candidate);
        if(value>agreement) { agreement=value;supported=candidate; }
    }
    if(agreement>Score(photo,broad,best)+.05 && Assess(photo,model,supported).validationGain>Assess(photo,model,best).validationGain+.10) {
        best=supported;best.error=1-Score(photo,samples,best);
    }
    ms[3]=clock.Lap();
    // Continuous final refinement: the coarse search finds the basin;
    // Nelder-Mead avoids quantising the final position, scale and turn.
    struct Vertex { std::array<double,4> p; double error; };
    const auto geometric=best;
    auto refinementSamples=Samples(model,95);
    if(refinementSamples.size()<24) refinementSamples=samples;
    best.error=1-Score(photo,refinementSamples,best,1,true);
    const std::array<double,4> origin={log(best.scale),best.x,best.y,best.angle};
    auto from = [&](const std::array<double,4>& p) {
        auto f=best; f.scale=exp(p[0]); f.x=p[1]; f.y=p[2]; f.angle=p[3]; return f;
    };
    auto vertex = [&](std::array<double,4> p) {
        if(std::abs(p[0]-origin[0])>.06 || std::abs(p[1]-origin[1])>4*geometric.scale ||
            std::abs(p[2]-origin[2])>4*geometric.scale || std::abs(p[3]-origin[3])>.020943951)
            return Vertex{p,1e6};
        return Vertex{p,1-Score(photo,refinementSamples,from(p),1,true)};
    };
    std::array<Vertex,5> simplex;
    simplex[0]=vertex(origin);
    const double delta[4]={.005,.75,.75,.00872664626};
    for(int i=0;i<4;++i) { auto p=origin;p[i]+=delta[i];simplex[i+1]=vertex(p); }
    for(int iteration=0;iteration<250;++iteration) {
        std::sort(simplex.begin(),simplex.end(),[](const auto& a,const auto& b){return a.error<b.error;});
        double spread=0;
        for(int i=1;i<5;++i) for(int j=0;j<4;++j)
            spread=std::max(spread,std::abs(simplex[i].p[j]-simplex[0].p[j])/delta[j]);
        if(spread<.001 && simplex[4].error-simplex[0].error<1e-8) break;
        std::array<double,4> centre={};
        for(int i=0;i<4;++i) for(int j=0;j<4;++j) centre[j]+=simplex[i].p[j]/4;
        auto point = [&](double factor) {
            auto p=centre; for(int j=0;j<4;++j) p[j]+=factor*(centre[j]-simplex[4].p[j]); return vertex(p);
        };
        const auto reflected=point(1);
        if(reflected.error<simplex[0].error) {
            const auto expanded=point(2); simplex[4]=expanded.error<reflected.error?expanded:reflected;
        } else if(reflected.error<simplex[3].error) simplex[4]=reflected;
        else {
            const auto contracted=point(reflected.error<simplex[4].error?.5:-.5);
            if(contracted.error<std::min(reflected.error,simplex[4].error)) simplex[4]=contracted;
            else for(int i=1;i<5;++i) {
                auto p=simplex[i].p; for(int j=0;j<4;++j) p[j]=(p[j]+simplex[0].p[j])*.5;
                simplex[i]=vertex(p);
            }
        }
    }
    for(const auto& v:simplex) if(v.error<best.error) { best=from(v.p);best.error=v.error; }
    ms[4]=clock.Lap();
    const auto turned=RefineTurn(photo,refinementSamples,best);
    if(Score(photo,samples,turned)>=Score(photo,samples,best)-.01) best=turned;
    best.error=1-Score(photo,samples,best);
    if(best.error>geometric.error+.03) best=geometric;
    ms[5]=clock.Lap();
    if(!Assess(photo,model,best).reliable) best=RecoverOutlineMatch(photo,model,initial,best);
    ms[6]=clock.Lap();
    auto refined=RefineProfiles(photo,model,best);
    ms[7]=clock.Lap();
    // The starting placement is a hypothesis too, decided like the others
    // by the held-out features rather than the fitted edges: on a half-
    // modelled blockout (DeathClaw Front, build 252 case, starting at the
    // owner's placement) the global search found a 25-degree, 62%-too-large
    // basin with the higher fitted score (.457 vs .363) while held-out
    // validation fell from .192 to .122.
    const auto start=Assess(photo,model,initial);
    if(start.reliable && start.validationGain>Assess(photo,model,refined).validationGain+.03) {
        best=initial;best.error=1-Score(photo,samples,best);
        refined=RefineProfiles(photo,model,best);
    }
    ms[8]=clock.Lap();
    if(trace) {trace->before=best;trace->after=refined;trace->ms=ms;}
    return refined;
}
} // namespace auto_fit_features
