#pragma once
#include "AutoFitFeatures.h"

// An independent proposal from the exterior boundary. Sampling and grouping
// use only curvature and spatial proximity; there are no object labels.
namespace auto_fit_geometry {
using auto_fit_features::Field;
using auto_fit_features::Pixel;
struct BoundaryPoint {double x,y,nx,ny,weight;int part=0;double angle=0;};
struct Edge {double x,y,nx,ny;};
struct Result {auto_fit::Fit fit;double score=0;int parts=0;bool reliable=false;std::vector<auto_fit::Fit> proposals;};

inline std::vector<double> Distance(const std::vector<unsigned char>& mask,int w,int h,bool seed) {
    std::vector<double> first(mask.size()),out(mask.size());
    auto line=[](const std::vector<double>& f) {
        const int n=int(f.size());std::vector<double> d(n),z(n+1);std::vector<int> v(n);int k=0;
        v[0]=0;z[0]=-1e30;z[1]=1e30;
        for(int q=1;q<n;++q) {
            double s;
            for(;;) {const int p=v[k];s=((f[q]+double(q)*q)-(f[p]+double(p)*p))/(2*(q-p));if(s>z[k] || !k)break;--k;}
            ++k;v[k]=q;z[k]=s;z[k+1]=1e30;
        }
        k=0;for(int q=0;q<n;++q) {while(z[k+1]<q)++k;const double dx=q-v[k];d[q]=dx*dx+f[v[k]];}
        return d;
    };
    for(int y=0;y<h;++y) {
        std::vector<double> f(w);for(int x=0;x<w;++x)f[x]=(bool(mask[y*w+x])==seed)?0:1e12;
        const auto d=line(f);for(int x=0;x<w;++x)first[y*w+x]=d[x];
    }
    for(int x=0;x<w;++x) {
        std::vector<double> f(h);for(int y=0;y<h;++y)f[y]=first[y*w+x];
        const auto d=line(f);for(int y=0;y<h;++y)out[y*w+x]=sqrt(d[y]);
    }
    return out;
}
inline std::pair<std::vector<double>,std::vector<double>> Derivatives(const std::vector<double>& f,int w,int h) {
    std::vector<double> x(f.size()),y(f.size());
    for(int j=0;j<h;++j)for(int i=0;i<w;++i) {
        const int a=std::max(i-1,0),b=std::min(i+1,w-1),c=std::max(j-1,0),d=std::min(j+1,h-1);
        x[j*w+i]=(f[j*w+b]-f[j*w+a])/(b-a);y[j*w+i]=(f[d*w+i]-f[c*w+i])/(d-c);
    }
    return {x,y};
}
inline std::pair<std::vector<int>,int> Labels(const std::vector<unsigned char>& mask,int w,int h) {
    std::vector<int> labels(mask.size());int count=0;
    for(int i=0;i<w*h;++i)if(mask[i] && !labels[i]) {
        ++count;std::vector<int> queue={i};labels[i]=count;
        for(size_t at=0;at<queue.size();++at) {
            const int p=queue[at],x=p%w,y=p/w;
            for(int dy=-1;dy<=1;++dy)for(int dx=-1;dx<=1;++dx) {
                const int a=x+dx,b=y+dy;if(a<0 || b<0 || a>=w || b>=h)continue;
                const int j=b*w+a;if(mask[j] && !labels[j]) {labels[j]=count;queue.push_back(j);}
            }
        }
    }
    return {labels,count};
}
struct Model {
    std::vector<BoundaryPoint> points;int parts=0;double span=0,cx=0,cy=0;
    std::vector<std::array<double,3>> moments;
    std::vector<unsigned char> interior;
    int anchor=-1;
};
inline Model Describe(const Field& f) {
    Model model;const int w=f.w,h=f.h;if(f.mask.size()!=size_t(w)*h || w<8 || h<8)return model;
    int x0=w,y0=h,x1=0,y1=0;
    for(int y=0;y<h;++y)for(int x=0;x<w;++x)if(f.mask[y*w+x]) {x0=std::min(x0,x);y0=std::min(y0,y);x1=std::max(x1,x);y1=std::max(y1,y);}
    model.cx=(x0+x1)*.5;model.cy=(y0+y1)*.5;model.span=hypot(double(x1-x0),double(y1-y0));
    if(model.span<20)return model;
    auto inside=Distance(f.mask,w,h,false),outside=Distance(f.mask,w,h,true);
    for(size_t i=0;i<inside.size();++i)inside[i]-=outside[i];
    const double sigma=2; // curvature is measured after suppressing raster stair steps
    const auto sdf=auto_fit_features::Blur(inside,w,h,sigma);
    auto [nx,ny]=Derivatives(sdf,w,h);
    for(size_t i=0;i<nx.size();++i) {const double length=hypot(nx[i],ny[i])+1e-9;nx[i]/=length;ny[i]/=length;}
    auto [dxx,dxy]=Derivatives(nx,w,h);auto [dyx,dyy]=Derivatives(ny,w,h);
    std::vector<double> curvature(nx.size());std::vector<unsigned char> positive(nx.size()),negative(nx.size());
    for(size_t i=0;i<nx.size();++i) {
        curvature[i]=dxx[i]+dyy[i];const bool band=fabs(sdf[i])<3;
        positive[i]=band && curvature[i]>.02;negative[i]=band && curvature[i]<-.02;
    }
    const auto [pos,np]=Labels(positive,w,h);const auto [neg,nn]=Labels(negative,w,h);
    Field normals;normals.w=w;normals.h=h;normals.image.resize(f.mask.size());
    for(size_t i=0;i<f.mask.size();++i)normals.image[i]=f.mask[i]?1:0;
    auto_fit_features::Gradients(normals,1.5);
    std::vector<BoundaryPoint> contour;
    for(int y=1;y<h-2;++y)for(int x=1;x<w-2;++x) {
        const int i=y*w+x;const bool a=f.mask[i],b=f.mask[i+1],c=f.mask[i+w+1],d=f.mask[i+w];
        std::array<std::array<double,2>,4> q;int n=0;
        if(a!=b)q[n++]={x+.5,double(y)};if(b!=c)q[n++]={double(x+1),y+.5};
        if(c!=d)q[n++]={x+.5,double(y+1)};if(d!=a)q[n++]={double(x),y+.5};
        for(int j=0;j+1<n;j+=2) {
            const double u=(q[j][0]+q[j+1][0])*.5,v=(q[j][1]+q[j+1][1])*.5;
            const double gx=Pixel(normals.dx,w,h,u,v),gy=Pixel(normals.dy,w,h,u,v),length=hypot(gx,gy);
            if(length>1e-6)contour.push_back({u,v,gx/length,gy/length,hypot(q[j][0]-q[j+1][0],q[j][1]-q[j+1][1])});
        }
    }
    struct Part {int label=0;double x=0,y=0,length=0,peak=0;int count=0;};
    auto parts=[&](const std::vector<int>& labels,int n,bool reverse) {
        std::vector<Part> result(n+1);
        for(const auto& p:contour) {
            const int x=std::clamp(int(floor(p.x+.5)),0,w-1),y=std::clamp(int(floor(p.y+.5)),0,h-1),i=y*w+x,j=labels[i];if(!j)continue;
            auto& part=result[j];part.label=j;part.x+=p.x;part.y+=p.y;part.length+=p.weight;++part.count;
            part.peak=std::max(part.peak,reverse?-Pixel(curvature,w,h,p.x,p.y):Pixel(curvature,w,h,p.x,p.y));
        }
        std::vector<Part> selected;
        for(auto p:result)if(p.count>=8 && p.peak>.12) {p.x/=p.count;p.y/=p.count;selected.push_back(p);}
        return selected;
    };
    const auto concave=parts(pos,np,false);if(concave.size()<3)return model;
    std::vector<unsigned char> visited(concave.size());std::vector<int> cluster;
    for(size_t i=0;i<concave.size();++i)if(!visited[i]) {
        std::vector<int> group={int(i)};visited[i]=1;
        for(size_t at=0;at<group.size();++at)for(size_t j=0;j<concave.size();++j)
            if(!visited[j] && hypot(concave[group[at]].x-concave[j].x,concave[group[at]].y-concave[j].y)<hypot(double(w),double(h))*.12) {visited[j]=1;group.push_back(int(j));}
        if(group.size()>cluster.size())cluster=group;
    }
    if(cluster.size()<3)return model;
    std::vector<int> selectedPos,selectedNeg;
    for(int i:cluster)selectedPos.push_back(concave[i].label);
    double prominence=0;
    for(const auto& part:parts(neg,nn,true)) {
        double nearest=1e30;for(int i:cluster)nearest=std::min(nearest,hypot(part.x-concave[i].x,part.y-concave[i].y));
        if(nearest>=model.span*.12)continue;
        // A protrusion between two notches is an informative geometric
        // anchor. Do not let robust trimming throw that anchor away.
        std::vector<std::pair<double,int>> neighbours;
        for(int i:cluster)neighbours.push_back({hypot(part.x-concave[i].x,part.y-concave[i].y),i});
        std::sort(neighbours.begin(),neighbours.end());
        const auto& a=concave[neighbours[0].second];const auto& b=concave[neighbours[1].second];
        const double dx=b.x-a.x,dy=b.y-a.y,t=std::clamp(((part.x-a.x)*dx+(part.y-a.y)*dy)/(dx*dx+dy*dy+1e-9),0.0,1.0);
        const double depth=hypot(part.x-a.x-t*dx,part.y-a.y-t*dy);
        if(depth>prominence) {prominence=depth;model.anchor=int(selectedPos.size()+selectedNeg.size());}
        selectedNeg.push_back(part.label);
    }
    model.parts=int(selectedPos.size()+selectedNeg.size());if(model.parts<4)return model;
    model.interior.resize(model.parts);for(size_t i=0;i<selectedPos.size();++i)model.interior[i]=1;
    std::vector<double> mass(model.parts);
    for(auto p:contour) {
        const int x=std::clamp(int(floor(p.x+.5)),0,w-1),y=std::clamp(int(floor(p.y+.5)),0,h-1),i=y*w+x;
        auto a=std::find(selectedPos.begin(),selectedPos.end(),pos[i]);auto b=std::find(selectedNeg.begin(),selectedNeg.end(),neg[i]);
        if(a==selectedPos.end() && b==selectedNeg.end())continue;
        p.part=a!=selectedPos.end()?int(a-selectedPos.begin()):int(selectedPos.size()+b-selectedNeg.begin());
        p.weight*=std::max(0.0,Pixel(curvature,w,h,p.x,p.y))+.002;mass[p.part]+=p.weight;model.points.push_back(p);
    }
    for(auto& p:model.points) {p.weight/=mass[p.part];p.angle=atan2(p.ny,p.nx);}
    model.moments.resize(model.parts);
    for(const auto& p:model.points) {model.moments[p.part][0]+=p.weight*p.nx;model.moments[p.part][1]+=p.weight*p.ny;}
    for(auto& m:model.moments)m[2]=std::max(0.0,1-m[0]*m[0]-m[1]*m[1]);
    return model;
}

inline Field DetailRegion(const Field& field,const Model& model) {
    Field region=field;
    if(model.parts<4 || model.points.empty()) {region.mask.clear();return region;}
    double nx=0,ny=0;
    for(const auto& m:model.moments) {nx+=m[0];ny+=m[1];}
    const double length=hypot(nx,ny);if(length<.2) {region.mask.clear();return region;}
    nx/=length;ny/=length;const double tx=-ny,ty=nx;
    double n0=1e30,n1=-1e30,t0=1e30,t1=-1e30;
    for(const auto& p:model.points) {
        const double n=p.x*nx+p.y*ny,t=p.x*tx+p.y*ty;
        n0=std::min(n0,n);n1=std::max(n1,n);t0=std::min(t0,t);t1=std::max(t1,t);
    }
    const double span=t1-t0;if(span<20) {region.mask.clear();return region;}
    n0-=span*.12;n1+=span*.5;t0-=span*.2;t1+=span*.2;
    for(int y=0;y<region.h;++y)for(int x=0;x<region.w;++x) {
        const double n=x*nx+y*ny,t=x*tx+y*ty;
        if(n<n0 || n>n1 || t<t0 || t>t1)region.mask[y*region.w+x]=0;
    }
    return region;
}

struct DirectionGrid {std::vector<double> distance,nx,ny;};
struct Photo {int w=0,h=0;std::vector<double> distance,nx,ny,innerDistance,innerXX,innerXY,innerYY;std::vector<DirectionGrid> directional;};
struct Tree {
    struct Node {Edge edge;int left=-1,right=-1;bool axis=false;};std::vector<Node> nodes;
    int Build(std::vector<Edge>& edges,size_t lo,size_t hi,bool axis) {
        if(lo==hi)return -1;const size_t mid=(lo+hi)/2;
        std::nth_element(edges.begin()+lo,edges.begin()+mid,edges.begin()+hi,[&](const Edge& a,const Edge& b){return axis?a.y<b.y:a.x<b.x;});
        const int at=int(nodes.size());nodes.push_back({edges[mid],-1,-1,axis});
        const int left=Build(edges,lo,mid,!axis),right=Build(edges,mid+1,hi,!axis);nodes[at].left=left;nodes[at].right=right;return at;
    }
    void Nearest(int at,double x,double y,int& best,double& distance) const {
        if(at<0)return;const auto& node=nodes[at];const double dx=x-node.edge.x,dy=y-node.edge.y,d=dx*dx+dy*dy;
        if(d<distance) {distance=d;best=at;}
        const double split=node.axis?dy:dx;Nearest(split<0?node.left:node.right,x,y,best,distance);
        if(split*split<distance)Nearest(split<0?node.right:node.left,x,y,best,distance);
    }
};
inline Photo Exterior(const Field& f) {
    Photo photo;std::vector<Edge> edges;
    for(const auto& direction:std::array<std::array<int,2>,8>{{{1,0},{-1,0},{0,1},{0,-1},{1,1},{1,-1},{-1,1},{-1,-1}}}) {
        const int dx=direction[0],dy=direction[1],lines=f.w+f.h+3,offset=f.w+f.h;
        const double step=hypot(double(dx),double(dy));
        const int size=2*(f.w+f.h)+5;
        std::vector<Edge> profile(size);std::vector<unsigned char> valid(size);std::vector<double> smoothX(size),smoothY(size);
        auto in=[&](int x,int y){return x>=4 && y>=4 && x<f.w-4 && y<f.h-4;};
        auto value=[&](int x,int y){return fabs((f.dx[y*f.w+x]*dx+f.dy[y*f.w+x]*dy)/step);};
        auto ray=[&](int sx,int sy) {
            if(in(sx-dx,sy-dy))return;
            int x=sx,y=sy;while(in(x,y) && value(x,y)<=3) {x+=dx;y+=dy;}
            if(!in(x,y))return;
            int bx=x,by=y;double peak=value(x,y);
            for(int a=x+dx,b=y+dy;in(a,b) && value(a,b)>3;a+=dx,b+=dy)if(value(a,b)>peak) {peak=value(a,b);bx=a;by=b;}
            const double a=value(bx-dx,by-dy),b=value(bx,by),c=value(bx+dx,by+dy),den=a-2*b+c;
            const double delta=den<0?std::clamp(.5*(a-c)/den,-.5,.5):0;
            const int line=-dy*sx+dx*sy+offset;
            profile[line]={bx+delta*dx,by+delta*dy,0,0};valid[line]=1;
        };
        for(int x=4;x<f.w-4;++x) {ray(x,4);ray(x,f.h-5);}
        for(int y=5;y<f.h-5;++y) {ray(4,y);ray(f.w-5,y);}
        const double sigma=3.5*step;const int radius=int(ceil(3.5*sigma));
        for(int line=0;line<size;++line) {
            double total=0,sx=0,sy=0;
            for(int j=std::max(0,line-radius);j<std::min(size,line+radius+1);++j)if(valid[j]) {
                const double weight=exp(-.5*(j-line)*(j-line)/(sigma*sigma));
                total+=weight;sx+=weight*profile[j].x;sy+=weight*profile[j].y;
            }
            if(total) {smoothX[line]=sx/total;smoothY[line]=sy/total;}
        }
        for(int line=1;line<size-1;++line)if(valid[line]) {
            double nx=-(smoothY[line+1]-smoothY[line-1]),ny=smoothX[line+1]-smoothX[line-1];
            const double length=hypot(nx,ny);if(length<1e-6)continue;nx/=length;ny/=length;
            if(nx*dx+ny*dy<0) {nx=-nx;ny=-ny;}
            edges.push_back({profile[line].x,profile[line].y,nx,ny});
        }
    }
    if(edges.size()<60)return photo;
    Tree tree;tree.nodes.reserve(edges.size());tree.Build(edges,0,edges.size(),false);
    photo.w=f.w;photo.h=f.h;photo.distance.resize(size_t(f.w)*f.h);photo.nx.resize(photo.distance.size());photo.ny.resize(photo.distance.size());
    concurrency::parallel_for(0,f.h,[&](int y){for(int x=0;x<f.w;++x) {
        int best=0;double distance=1e30;tree.Nearest(0,x,y,best,distance);const size_t i=size_t(y)*f.w+x;
        photo.distance[i]=sqrt(distance);photo.nx[i]=tree.nodes[best].edge.nx;photo.ny[i]=tree.nodes[best].edge.ny;
    }});
    photo.directional.resize(8);
    for(int bin=0;bin<8;++bin) {
        std::vector<Edge> selected;
        for(const auto& edge:edges) {
            const int orientation=std::min(7,int((atan2(edge.ny,edge.nx)+3.141592653589793)*8/(2*3.141592653589793)));
            if(orientation==bin)selected.push_back(edge);
        }
        auto& grid=photo.directional[bin];grid.distance.assign(photo.distance.size(),1e6);grid.nx.resize(photo.distance.size());grid.ny.resize(photo.distance.size());
        if(selected.empty())continue;
        Tree oriented;oriented.nodes.reserve(selected.size());oriented.Build(selected,0,selected.size(),false);
        concurrency::parallel_for(0,f.h,[&](int y){for(int x=0;x<f.w;++x) {
            int best=0;double distance=1e30;oriented.Nearest(0,x,y,best,distance);const size_t i=size_t(y)*f.w+x;
            grid.distance[i]=sqrt(distance);grid.nx[i]=oriented.nodes[best].edge.nx;grid.ny[i]=oriented.nodes[best].edge.ny;
        }});
    }
    std::vector<double> magnitude(f.image.size());
    for(size_t i=0;i<magnitude.size();++i)magnitude[i]=hypot(f.dx[i],f.dy[i]);
    edges.clear();
    for(int y=3;y<f.h-3;++y)for(int x=3;x<f.w-3;++x) {
        const int i=y*f.w+x;const double length=magnitude[i];if(length<3)continue;
        const double nx=f.dx[i]/length,ny=f.dy[i]/length;
        const double a=Pixel(magnitude,f.w,f.h,x-nx,y-ny),b=Pixel(magnitude,f.w,f.h,x+nx,y+ny);
        if(length<a || length<b)continue;
        const double denominator=a-2*length+b,delta=denominator<0?std::clamp(.5*(a-b)/denominator,-.5,.5):0;
        edges.push_back({x+delta*nx,y+delta*ny,nx,ny});
    }
    if(edges.size()>=60) {
        Tree inner;inner.nodes.reserve(edges.size());inner.Build(edges,0,edges.size(),false);
        photo.innerDistance.resize(magnitude.size());photo.innerXX.resize(magnitude.size());photo.innerXY.resize(magnitude.size());photo.innerYY.resize(magnitude.size());
        concurrency::parallel_for(0,f.h,[&](int y){for(int x=0;x<f.w;++x) {
            int best=0;double distance=1e30;inner.Nearest(0,x,y,best,distance);const size_t i=size_t(y)*f.w+x;
            const auto& edge=inner.nodes[best].edge;
            photo.innerDistance[i]=sqrt(distance);photo.innerXX[i]=edge.nx*edge.nx;photo.innerXY[i]=edge.nx*edge.ny;photo.innerYY[i]=edge.ny*edge.ny;
        }});
    }
    return photo;
}
// Score keeps per-part sums on the stack; Search declines larger models.
constexpr int kMaxParts=64;
inline double Score(const Photo& photo,const Model& model,const auto_fit::Fit& fit,std::vector<double>* support=nullptr) {
    // Callers index support by part: size it on every return (build 249
    // crashed here on a spiky DeathClaw outline with more than 64 parts).
    if(support)support->assign(std::max(model.parts,0),0.0);
    if(photo.distance.empty() || !model.parts || model.parts>kMaxParts || fit.scale<=0)return 0;
    std::array<double,kMaxParts> scores={};std::array<std::array<double,4>,kMaxParts> moments={};
    const double c=cos(fit.angle),s=sin(fit.angle);
    for(const auto& p:model.points) {
        const double dx=p.x-fit.x,dy=p.y-fit.y,x=(c*dx+s*dy)/fit.scale+(photo.w-1)*.5,y=(-s*dx+c*dy)/fit.scale+(photo.h-1)*.5;
        if(x<1 || y<1 || x>=photo.w-2 || y>=photo.h-2)continue;
        const bool inner=model.interior[p.part] && !photo.innerDistance.empty();
        const double distance=Pixel(inner?photo.innerDistance:photo.distance,photo.w,photo.h,x,y);
        if(inner) {
            const double nx=c*p.nx+s*p.ny,ny=-s*p.nx+c*p.ny;
            const double xx=Pixel(photo.innerXX,photo.w,photo.h,x,y),xy=Pixel(photo.innerXY,photo.w,photo.h,x,y),yy=Pixel(photo.innerYY,photo.w,photo.h,x,y);
            scores[p.part]+=p.weight*std::clamp(nx*nx*xx+2*nx*ny*xy+ny*ny*yy,0.0,1.0)*exp(-distance*distance/8);
            continue;
        }
        double nx=0,ny=0,bestValue=-1;
        const int orientation=(int(floor((p.angle-fit.angle+3.141592653589793)*8/(2*3.141592653589793)))%8+8)%8;
        for(int offset=-1;offset<=1;++offset) {
            const auto& grid=photo.directional[(orientation+offset+8)%8];
            const double d=Pixel(grid.distance,photo.w,photo.h,x,y);if(d>12)continue;
            const double gx=Pixel(grid.nx,photo.w,photo.h,x,y),gy=Pixel(grid.ny,photo.w,photo.h,x,y);
            const double dot=std::max(0.0,p.nx*(c*gx-s*gy)+p.ny*(s*gx+c*gy)),value=dot*dot*exp(-d*d/8);
            if(value>bestValue) {bestValue=value;nx=gx;ny=gy;}
        }
        if(bestValue<0)continue;
        scores[p.part]+=p.weight*bestValue;
        const double px=c*nx-s*ny,py=s*nx+c*ny;
        auto& m=moments[p.part];m[0]+=p.weight*px;m[1]+=p.weight*py;m[2]+=p.weight*(px*px+py*py);m[3]+=p.weight*(p.nx*px+p.ny*py);
    }
    // A straight edge can agree with the average direction of a bend.
    // Require its changing normals to correlate as a complete profile.
    for(int i=0;i<model.parts;++i) {
        if(model.interior[i])continue;
        const auto& m=moments[i];const auto& n=model.moments[i];
        const double covariance=m[3]-n[0]*m[0]-n[1]*m[1],variance=std::max(0.0,m[2]-m[0]*m[0]-m[1]*m[1]);
        // Correlation alone also accepts a sharp bend against a nearly
        // straight line whose tiny direction changes happen to correlate.
        // Balance the normal-profile energies as well as their directions.
        scores[i]*=std::clamp((model.interior[i]?fabs(covariance):covariance)/(std::max(n[2],variance)+1e-8),0.0,1.0);
    }
    if(support)support->assign(scores.begin(),scores.begin()+model.parts);
    const int keep=std::max(3,int(ceil(model.parts*.8)));double value=0;
    if(model.anchor>=0) {
        value=log(scores[model.anchor]+.01);scores[model.anchor]=-1;
        std::sort(scores.begin(),scores.begin()+model.parts,std::greater<double>());
        for(int i=0;i<keep-1;++i)value+=log(scores[i]+.01);
    } else {
        std::sort(scores.begin(),scores.begin()+model.parts,std::greater<double>());
        for(int i=0;i<keep;++i)value+=log(scores[i]+.01);
    }
    return exp(value/keep);
}
inline Result Search(const Photo& photo,const Model& model,const auto_fit::Fit& initial) {
    Result result;result.fit=initial;result.parts=model.parts;
    if(model.parts<4 || model.parts>kMaxParts || model.points.empty())return result;
    if(photo.distance.empty())return result;
    const double base=model.span/hypot(double(photo.w),double(photo.h));
    const double angle=round(initial.angle/(3.141592653589793/6))*(3.141592653589793/6);
    auto objective=[&](const auto_fit::Fit& f) {
        const double scale=log(f.scale/base)/.3,x=(f.x-model.cx)/(model.span*.2),y=(f.y-model.cy)/(model.span*.2),turn=(f.angle-angle)/.3;
        return Score(photo,model,f)-.03*(scale*scale+x*x+y*y+turn*turn);
    };
    constexpr size_t nz=25,na=31,nt=41,total=nz*na*nt*nt;
    std::vector<auto_fit::Fit> candidates(total);
    concurrency::parallel_for(size_t(0),(total+255)/256,[&](size_t block){
        for(size_t i=block*256;i<std::min(total,(block+1)*256);++i) {
            size_t index=i;const int x=int(index%nt)-20;index/=nt;const int y=int(index%nt)-20;index/=nt;
            const int a=int(index%na)-15;index/=na;const int z=int(index)-12;
            auto f=initial;f.scale=base*exp(z*.02);f.x=model.cx+x*model.span*.005;f.y=model.cy+y*model.span*.005;f.angle=angle+a*3.141592653589793/90;
            f.error=-objective(f);candidates[i]=f;
        }
    });
    std::stable_sort(candidates.begin(),candidates.end(),[](const auto& a,const auto& b){return a.error<b.error;});
    std::vector<auto_fit::Fit> seeds;
    for(const auto& f:candidates) {
        bool distinct=true;
        for(const auto& p:seeds)if(hypot(f.x-p.x,f.y-p.y)<4 && fabs(log(f.scale/p.scale))<.04 && fabs(f.angle-p.angle)<.07)distinct=false;
        if(distinct)seeds.push_back(f);if(seeds.size()==32)break;
    }
    concurrency::parallel_for(size_t(0),seeds.size(),[&](size_t i){seeds[i]=auto_fit_features::MinimizeLocal(seeds[i],objective,.06,4,3.141592653589793/45);seeds[i].error=-objective(seeds[i]);});
    const auto best=*std::min_element(seeds.begin(),seeds.end(),[](const auto& a,const auto& b){return a.error<b.error;});
    std::vector<double> support;result.score=Score(photo,model,best,&support);
    int agrees=0;for(double value:support)agrees+=value>.2;
    bool exteriorSupported=true;for(int i=0;i<model.parts;++i)if(!model.interior[i] && support[i]<.1)exteriorSupported=false;
    result.reliable=result.score>.30 && agrees>=std::max(3,int(ceil(model.parts*.8))) && exteriorSupported;
    result.fit=best;result.proposals=seeds;return result;
}
inline Result Search(const Field& image,const Field& field,const auto_fit::Fit& initial) {
    const auto model=Describe(field);
    if(model.parts<4 || model.points.empty()) {Result result;result.fit=initial;result.parts=model.parts;return result;}
    return Search(Exterior(image),model,initial);
}
} // namespace auto_fit_geometry

