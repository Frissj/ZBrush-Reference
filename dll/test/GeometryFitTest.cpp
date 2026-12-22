#include "../AutoFitGeometry.h"
#include <cstdio>
#include <string>
static auto_fit_features::Field ReadField(FILE* file) {
    auto_fit_features::Field field;int dimensions[4];double values[2];
    if(fread(dimensions,sizeof dimensions,1,file)!=1 || fread(values,sizeof values,1,file)!=1)return field;
    field.w=dimensions[0];field.h=dimensions[1];field.erosion=dimensions[2];field.sampleStride=dimensions[3];field.epsilon=values[0];field.depthPixelStep=values[1];
    auto read=[&](auto& v) {unsigned n=0;if(fread(&n,sizeof n,1,file)!=1 || n>10000000)return;v.resize(n);if(n)fread(v.data(),sizeof(v[0]),n,file);};
    read(field.image);read(field.dx);read(field.dy);read(field.mask);return field;
}
int main(int argc,char** argv) {
    if(argc<2)return 2;FILE* file=fopen(argv[1],"rb");if(!file)return 2;
    auto field=ReadField(file),image=ReadField(file);double mapping[12];
    const bool loaded=fread(mapping,sizeof mapping,1,file)==1;fclose(file);if(!loaded)return 2;
    if(argc>=7 && atof(argv[6])>0)auto_fit_features::Gradients(image,atof(argv[6]));
    const auto model=auto_fit_geometry::Describe(field);const auto photo=auto_fit_geometry::Exterior(image);
    printf("parts %d anchor %d span %.4f centre %.3f %.3f\n",model.parts,model.anchor,model.span,model.cx,model.cy);
    if(FILE* dump=fopen((std::string(argv[1])+".geometry-grid.bin").c_str(),"wb")) {
        const int dims[]={photo.w,photo.h};fwrite(dims,sizeof dims,1,dump);
        auto dumpVector=[&](const auto& a){fwrite(a.data(),sizeof(double),a.size(),dump);};
        dumpVector(photo.innerDistance);dumpVector(photo.innerXX);dumpVector(photo.innerXY);dumpVector(photo.innerYY);
        for(const auto& g:photo.directional){dumpVector(g.distance);dumpVector(g.nx);dumpVector(g.ny);}
        fclose(dump);
    }

    if(FILE* points=fopen((std::string(argv[1])+".points.csv").c_str(),"w")) {
        for(const auto& p:model.points)fprintf(points,"%d,%.9f,%.9f,%.9f,%.9f,%.9f\n",p.part,p.x,p.y,p.nx,p.ny,p.weight);
        fclose(points);
    }
    for(int i=0;i<model.parts;++i) {
        double x=0,y=0;for(const auto& p:model.points)if(p.part==i) {x+=p.weight*p.x;y+=p.weight*p.y;}
        printf("part %d centre %.3f %.3f variance %.5f\n",i,x,y,model.moments[i][2]);
    }
    auto show=[&](const char* name,const auto_fit::Fit& fit) {
        const double scale=fit.scale*mapping[0]*mapping[1]/(mapping[3]*mapping[4]);
        const double x=mapping[7]+((fit.x+.5)*mapping[1]+mapping[2]-mapping[5])/mapping[4]-mapping[9]*.5;
        const double y=mapping[8]+((fit.y+.5)*mapping[1]+mapping[2]-mapping[6])/mapping[4]-mapping[10]*.5;
        std::vector<double> support;const double score=auto_fit_geometry::Score(photo,model,fit,&support);
        printf("%s %.4f %.4f %.4f %.4f score %.6f support",name,scale*100,x,y,fit.angle*180/3.141592653589793,score);
        for(double value:support)printf(" %.4f",value);puts("");
    };
    auto_fit::Fit initial;initial.angle=mapping[11]*3.141592653589793/180;
    auto_fit_geometry::Result result;
    if(argc<8) {
        result=auto_fit_geometry::Search(photo,model,initial);show("SEARCH",result.fit);
        if(FILE* poses=fopen((std::string(argv[1])+".proposals.csv").c_str(),"w")) {
            for(const auto& fit:result.proposals)fprintf(poses,"%.9f,%.9f,%.9f,%.9f\n",fit.scale,fit.x,fit.y,fit.angle);
            fclose(poses);
        }
    }
    if(argc>=6) {
        auto fit=initial;fit.scale=atof(argv[2])/100*mapping[3]*mapping[4]/(mapping[0]*mapping[1]);fit.angle=atof(argv[5])*3.141592653589793/180;
        fit.x=(mapping[5]+mapping[4]*(mapping[9]*.5+atof(argv[3])-mapping[7])-mapping[2])/mapping[1]-.5;
        fit.y=(mapping[6]+mapping[4]*(mapping[10]*.5+atof(argv[4])-mapping[8])-mapping[2])/mapping[1]-.5;
        show("BENCHMARK",fit);
    }
    if(argc>=8) {
        FILE* poses=fopen(argv[7],"r");if(!poses)return 2;
        auto fit=initial;while(fscanf(poses,"%lf,%lf,%lf,%lf",&fit.scale,&fit.x,&fit.y,&fit.angle)==4)show("POSE",fit);
        fclose(poses);return 0;
    }
    const auto region=auto_fit_geometry::DetailRegion(field,model);
    if(!region.mask.empty()) {
        initial.scale=mapping[3]*mapping[4]/(mapping[0]*mapping[1]);
        initial.x=(mapping[5]+mapping[4]*(mapping[9]*.5-mapping[7])-mapping[2])/mapping[1]-.5;
        initial.y=(mapping[6]+mapping[4]*(mapping[10]*.5-mapping[8])-mapping[2])/mapping[1]-.5;
        const auto baseline=auto_fit_features::Search(image,field,initial);show("BASELINE",baseline);
        const auto regional=auto_fit_features::Search(image,region,baseline);show("REGIONAL",regional);
        const auto evidence=auto_fit_features::Assess(image,region,regional);
        printf("region samples %zu evidence gain %.4f validation %.4f regions %d reliable %d\n",auto_fit_features::Samples(region).size(),evidence.gain,evidence.validationGain,evidence.supportedRegions,evidence.reliable?1:0);
        const auto samples=auto_fit_features::Samples(region);
        auto local=result.fit;
        auto objective=[&](const auto_fit::Fit& f){return auto_fit_features::Score(image,samples,f)+.1*auto_fit_geometry::Score(photo,model,f);};
        double value=-1;
        for(int a=-1;a<=1;++a)for(int y=-1;y<=1;++y)for(int x=-1;x<=1;++x) {
            auto start=result.fit;start.x+=x*4;start.y+=y*4;start.angle+=a*3.141592653589793/60;
            const auto f=auto_fit_features::MinimizeLocal(start,objective,.08,4,3.141592653589793/60);
            if(objective(f)>value) {value=objective(f);local=f;}
        }
        show("LOCAL",local);
    }
    return 0;
}
