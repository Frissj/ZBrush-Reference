#include "../ReferenceScaler.cpp"
static int failures=0;
static void Check(bool ok,const char* text) { printf("%s %s\n",ok?"PASS":"FAIL",text); failures+=!ok; }
static void WriteFeatureField(FILE* f,const auto_fit_features::Field& field) {
	const int dimensions[]={field.w,field.h,field.erosion,field.sampleStride};
	const double values[]={field.epsilon,field.depthPixelStep};
	fwrite(dimensions,sizeof dimensions,1,f);fwrite(values,sizeof values,1,f);
	auto write=[&](const auto& v) {const unsigned n=unsigned(v.size());fwrite(&n,sizeof n,1,f);if(n)fwrite(v.data(),sizeof(v[0]),n,f);};
	write(field.image);write(field.dx);write(field.dy);write(field.mask);
}
static void TestCamViewSlots()
{
	bool matches = true, decodes = true;
	std::vector<int> found;
	for (int slot = 0; slot < kDefaultView; ++slot) {
		const auto& m = kSnapMatrices[slot];
		const int code = RotCode(m.data());
		const int match = ViewSlotForCode(code);
		if (match != slot) printf("Camera slot %d classified as %d (code %d)\n", slot, match, code);
		matches = matches && match == slot;
		found.push_back(code);
		double raw[9];
		DecodeViewCode(kViewCodes[slot], raw);
		for (int i = 0; i < 9; ++i) decodes = decodes && fabs(raw[i] - m[i]) < .001;
	}
	std::sort(found.begin(), found.end());
	Check(kDefaultView == 40 && matches && std::adjacent_find(found.begin(), found.end()) == found.end(),
		"all 40 CamView orientations have distinct recognized camera slots");
	Check(decodes, "saved CamView codes decode to their full 3D orientations");
	gViews[4].used = true;
	gViews[4].codes = {kPoleCode + 1};
	Check(ReferenceSlotForCodes({kPoleCode + 1}) == 4, "legacy rolled Top reference is retained");
	gViews[26].used = true;
	Check(ReferenceSlotForCodes({kPoleCode + 1}) == 26, "a separate Top roll reference overrides the legacy reference");
	gViews[4] = {}; gViews[26] = {};
	bool grid = true;
	for (int i = 0; i < kDefaultView; ++i) {
		const auto& view = kSnapViews[kReferenceAtlasOrder[i]];
		grid = grid && (2 - view.pitch / 45 == i / 8) && ((view.yaw / 45 + 8) % 8 == i % 8);
	}
	Check(grid, "additional option grid matches every tile of ZBrush's atlas");
}
int main(int argc,char** argv) {
	if(argc<2) return 2;
	gTesting=true; gDataFolder=Widen(argv[1]); if(gDataFolder.back()!=L'\\') gDataFolder+=L'\\';
	gProjectDir=gDataFolder; gProjectTried=gViewsLoaded=true; EnsureLock();
	TestCamViewSlots();
	const int w=640,h=480;
	gKeyW=w; gKeyH=h; gKeyShare.assign(size_t(w)*h,255);
	std::vector<float> plane(size_t(w)*h,32608);
	for(int y=0;y<h;++y) for(int x=0;x<w;++x)
		if(std::pow((x+0.5-350)/100,2)+std::pow((y+0.5-240)/150,2)<1) {
			plane[y*w+x]=-100; gKeyShare[y*w+x]=0;
		}
	const auto cleanCapture=gKeyShare;
	const auto cleanPlane=plane;
	gDepth={}; gDepth.ok=true; gDepth.base=reinterpret_cast<uintptr_t>(plane.data());
	gDepth.w=w; gDepth.h=h; gDepth.pitch=w*4; gDepth.stride=4; gDepth.scale=1; gDepth.bg=32608;
	gOverlay={}; gOverlay.docW=w; gOverlay.docH=h;
	gOverlay.ax=gOverlay.px=w/2; gOverlay.ay=gOverlay.py=h/2; gOverlay.visible=true;
	gActiveView=0; gViewAway=false; gViews[0].used=true;
	Check(AutoFitDepthReady(gOverlay),"depth reads on a clear canvas");
	View grid; grid.gw=400; grid.gh=300; grid.cell=3.2; grid.u0=-320; grid.v0=-240;
	std::vector<unsigned char> baseline,behindPalette;
	SampleSilhouette(gOverlay,0,0,grid,baseline,true);
	View savedOutline=grid; savedOutline.mask=baseline;
	auto cropped=baseline;
	for(int y=0;y<125;++y) for(int x=0;x<grid.gw;++x) cropped[y*grid.gw+x]=0;
	Check(CompleteFitSilhouette(grid,savedOutline,cropped)>0 && cropped==baseline,
		"off-screen outline is completed from a matching saved view");
	View wrong=savedOutline;
	for(int y=0;y<grid.gh;++y) for(int x=0;x<grid.gw;++x)
		wrong.mask[y*grid.gw+x]=x>=80?baseline[y*grid.gw+x-80]:1;
	cropped=baseline;
	for(int y=0;y<125;++y) for(int x=0;x<grid.gw;++x) cropped[y*grid.gw+x]=0;
	const auto beforeCompletion=cropped;
	Check(CompleteFitSilhouette(grid,wrong,cropped)==0 && cropped==beforeCompletion,
		"an unrelated saved outline cannot replace cropped depth");
	// The JRef palette over the left of the canvas and the model, as the blits
	// mark it (128: drawn over the canvas).
	for(int y=0;y<h;++y) for(int x=0;x<336;++x) gKeyShare[y*w+x]=128;
	const auto samples=DepthSamples(gOverlay,600);
	bool unobscured=!samples.empty();
	for(const auto& sample:samples) unobscured=unobscured && sample.x>=336;
	Check(unobscured,"depth samples leave out palette pixels");
	SampleSilhouette(gOverlay,0,0,grid,behindPalette,true);
	Check(behindPalette==baseline,"Auto Fit sees the complete model silhouette behind the palette");
	// Run the full production fitting path, including photo load, depth
	// validation, registration, applying placement and saving the undo step.
	StartGdiplus();
	Gdiplus::Bitmap photo(w,h,PixelFormat24bppRGB);
	{
		Gdiplus::Graphics draw(&photo); draw.Clear(Gdiplus::Color(255,255,255));
		Gdiplus::SolidBrush ink(Gdiplus::Color(30,30,30));
		draw.FillEllipse(&ink,250,90,200,300);
	}
	Check(WritePng(gDataFolder+L"autofit-depth-photo.png",photo),"synthetic reference saved in test scratch folder");
	{
		Gdiplus::Bitmap alternate(200, 450, PixelFormat24bppRGB);
		{ Gdiplus::Graphics fill(&alternate); fill.Clear(Gdiplus::Color(140, 140, 140)); }
		Check(WritePng(gDataFolder + L"second-preview.png", alternate), "alternative reference saved in test scratch folder");
	}
	{
		const OverlayState original = gOverlay;
		const int originalActive = gActiveView, originalCamera = gCameraView, originalLast = gLastSnapped;
		const bool originalAway = gViewAway, originalAwait = gAwaitModel;
		const double originalScale = gAnchorScale;
		const std::string originalPath = gOverlayPath;
		const std::wstring first = gDataFolder + L"autofit-depth-photo.png", second = gDataFolder + L"second-preview.png";
		double anchor[] = {100, 320, 240, 0, 0, 0};
		BlankView();
		Check(AddReferenceImages(14, anchor, {first}) == 1 && ReferenceCount(14) == 1 &&
			gActiveView == -2 && gOverlayPath.empty(),
			"loading Upper Back from an unsnapped camera stores the reference without displaying it");
		Check(ViewTickCodes({kViewCodes[14]}) == 24 && gActiveView == 14 && gOverlayPath == gViews[14].path,
			"snapping to Upper Back activates the previously loaded reference");
		const auto shownPath = gOverlayPath;
		ViewTickCodes({});
		Check(AddReferenceImages(19, anchor, {second}) == 1 && gActiveView == 14 && gOverlayPath == shownPath,
			"adding a different reference while between snaps leaves the previous display alone");
		Check(AddReferenceImages(14, anchor, {second}) == 1 && ReferenceCount(14) == 2 &&
			gActiveView == -2 && gOverlayPath.empty(),
			"a newly selected alternative for an unsnapped view waits for a matching snap");
		Check(ViewTickCodes({kViewCodes[14]}) == 24 && gActiveView == 14 && gOverlayPath == gViews[14].path &&
			gOverlayPath != shownPath,
			"matching the view again activates the newly selected alternative");
		gAwaitModel = true;
		Check(AddReferenceImages(20, anchor, {first}, true) == 1 && gViews[20].provisional && gActiveView == 20 &&
			gOverlayPath == gViews[20].path && gViewAway,
			"loading before a model is in Edit still displays its provisional reference");
		for (int slot : {14, 19, 20}) {
			gViews[slot] = {};
			gReferences[slot] = {};
		}
		gOverlay = original;
		gActiveView = originalActive; gCameraView = originalCamera; gLastSnapped = originalLast;
		gViewAway = originalAway; gAwaitModel = originalAwait; gAnchorScale = originalScale;
		gOverlayPath = originalPath;
		gViewJob = 0;
		SaveViews();
	}
	gImgW=w; gImgH=h; gOverlayPath="autofit-depth-photo.png";
	gActiveView=0; gViewAway=false; gMode=0;
	gViews[0].used=true; gViews[0].path=gOverlayPath;
	gOverlay.imgSX=gOverlay.imgSY=0.8; gOverlay.imgX=40; gOverlay.imgY=-20;
	const auto before=AdjustNow();
	SaveAdjustToView();
	const int fit=AutoFitOnOverlay();
	if(fit!=1) printf("AutoFitOnOverlay returned %d\n",fit);
	Check(fit==1,"full Auto Fit succeeds with the JRef palette covering part of the model");
	Check(fit==1 && fabs(gOverlay.imgSX-1)<0.02 && fabs(gOverlay.imgX)<3 && fabs(gOverlay.imgY)<3,
		"full Auto Fit applies the recovered photo placement");
	Check(!gViews[0].undo.empty() && gViews[0].undo.back().placement==before,"full Auto Fit keeps the previous placement as one undo step");
	{
		const OverlayState oldOverlay = gOverlay;
		bool allFit = true;
		for (int slot : {6, 11, 19, 26, 33}) {
			gActiveView = slot;
			gViews[slot] = {};
			gViews[slot].used = true;
			gViews[slot].path = gOverlayPath;
			gReferences[slot].entries = {gViews[slot]};
			gReferences[slot].maskIds = {0};
			AdjustApply({0.8, 0.8, 40, -20, 0});
			const int result = AutoFitOnOverlay();
			const bool success = result == 1 && fabs(gOverlay.imgSX - 1) < .02 && fabs(gOverlay.imgX) < 3 && fabs(gOverlay.imgY) < 3;
			printf("%s silhouette Auto Fit at %s (result %d)\n", success ? "PASS" : "FAIL", kSnapViews[slot].name, result);
			allFit = success && allFit;
			gViews[slot] = {}; gReferences[slot] = {};
		}
		Check(allFit, "full production fit supports diagonals, upper/lower views and rolled poles");
		gActiveView = 0;
		gOverlay = oldOverlay;
	}
	const auto onDisk = [&]() {
		View saved;
		FILE* file = jefstore::OpenRead(ViewsPath());
		bool read = false;
		if (file) {
			char line[8192];
			read = fgets(line, sizeof line, file) && ReadView(line, saved);
			fclose(file);
		}
		return read ? std::optional{saved.Placement()} : std::nullopt;
	};
	const auto automatic = AdjustNow();
	SaveViews();
	Check(onDisk() == before, "saving project metadata leaves the manual placement on disk after Auto Fit");
	Check(AdjustUndo(false) && AdjustNow() == before && AdjustUndo(true) && AdjustNow() == automatic && onDisk() == before,
		"undo and redo keep the automatic placement temporary");
	AdjustRemember(automatic);
	gOverlay.imgX = 24;
	SaveAdjustToView();
	const auto manual = onDisk();
	const auto shown = AdjustNow();
	Check(manual && fabs(manual->sx - shown.sx) < 1e-6 && fabs(manual->sy - shown.sy) < 1e-6 &&
		fabs(manual->x - shown.x) < 1e-6 && fabs(manual->y - shown.y) < 1e-6 && fabs(manual->rot - shown.rot) < 1e-6,
		"an explicit placement adjustment is saved");
	Check(AdjustUndo(false) && AdjustNow() == automatic && onDisk() == before,
		"undoing a manual edit restores the stored placement and the temporary fit");
	// The result does not depend on where the image was before: a placement
	// moved, scaled and turned off by hand fits back to the same place.
	{
		const auto good=AdjustNow();
		const AdjustState starts[]={{2.4,2.4,-260,180,-25},{0.35,0.35,230,-150,40},{1,1,0,0,0}};
		bool same=fit==1;
		for(const auto& s:starts) {
			AdjustApply(s);
			const int again=AutoFitOnOverlay();
			const auto got=AdjustNow();
			const bool ok=again==1 && fabs(got.sx-good.sx)<.01 && fabs(got.x-good.x)<1 && fabs(got.y-good.y)<1 && fabs(got.rot-good.rot)<.5;
			if(!ok) printf("  from width %.2f x %.0f y %.0f turn %.0f: result %d, width %.4f x %.2f y %.2f turn %.2f\n",s.sx,s.x,s.y,s.rot,again,got.sx,got.x,got.y,got.rot);
			same=same && ok;
		}
		Check(same,"Auto Fit gives the same placement from a badly moved, scaled and turned start");
		AdjustApply(good);
	}
	{
		const auto front = AdjustNow();
		AdjustRemember(front);
		gOverlay.imgX += 16;
		SaveAdjustToView();
		const auto frontEdited = AdjustNow();
		gActiveView = 1;
		gViews[1].used = true;
		gViews[1].path = gOverlayPath;
		AdjustApply({0.8, 0.8, 40, -20, 0});
		const auto backStart = AdjustNow();
		const int back = AutoFitOnOverlay();
		Check(back == 1 && fabs(gOverlay.imgSX - 1) < .02 && fabs(gOverlay.imgX) < 3 && fabs(gOverlay.imgY) < 3,
			"Auto Fit still applies a clear Back match");
		const auto backFitted = AdjustNow();
		gActiveView = 0;
		AdjustApply(gViews[0].Placement());
		Check(AdjustUndo(false) && AdjustNow() == front && AdjustUndo(true) && AdjustNow() == frontEdited,
			"Front undo and redo survive fitting Back");
		gActiveView = 1;
		AdjustApply(gViews[1].Placement());
		Check(AdjustUndo(false) && AdjustNow() == backStart && AdjustUndo(true) && AdjustNow() == backFitted,
			"Back undo and redo survive returning to Front");
		gActiveView = 0;
		AdjustApply(gViews[0].Placement());
		gOverlay.offX = 32;
		gOverlay.offY = -18;
		gOverlay.imgX += gOverlay.offX;
		gOverlay.imgY += gOverlay.offY;
		Check(AdjustUndo(false) && AdjustNow() == front && AdjustUndo(true) && AdjustNow() == frontEdited,
			"placement history stays in the snapped view after a pan correction");
	}
	{
		const auto original = AdjustNow();
		auto& refs = gReferences[0];
		refs.entries.resize(2);
		refs.maskIds = {0, 1};
		refs.entries[1].used = true;
		refs.entries[1].path = gOverlayPath;
		SetReference(0, 1);
		AdjustApply(gViews[0].Placement());
		const auto alternate = AdjustNow();
		AdjustRemember(alternate);
		gOverlay.imgY = 12;
		SaveAdjustToView();
		const auto alternateEdited = AdjustNow();
		SetReference(0, 0);
		AdjustApply(gViews[0].Placement());
		Check(AdjustUndo(false) && AdjustUndo(true) && AdjustNow() == original,
			"returning from an alternate keeps the first reference's history");
		SetReference(0, 1);
		AdjustApply(gViews[0].Placement());
		Check(AdjustUndo(false) && AdjustNow() == alternate && AdjustUndo(true) && AdjustNow() == alternateEdited,
			"the alternate has its own placement history after switching references");
		SetReference(0, 0);
		AdjustApply(gViews[0].Placement());
		refs = ReferenceSet{};
	}
	// An empty plane has no model to fit: refused, the placement left alone.
	std::fill(plane.begin(),plane.end(),32608.0f);
	const auto fitted=AdjustNow();
	Check(AutoFitOnOverlay()!=1 && AdjustNow()==fitted,"an empty depth plane is refused and the placement kept");
	plane=cleanPlane;
	// Zoomed in so only a sliver of the model is on screen (the viewport a
	// strip across its middle), with its whole outline saved: most of the
	// silhouette would be borrowed, so Auto Fit refuses and keeps the placement.
	{
		const View keep=gViews[0];
		static_cast<View&>(gViews[0])=savedOutline; gViews[0].used=true; gViews[0].path=gOverlayPath;
		gViewX0=0; gViewX1=w; gViewY0=225; gViewY1=255;
		const auto placed=AdjustNow();
		const int sliver=AutoFitOnOverlay();
		if(sliver!=-5) printf("  sliver of the model: result %d\n",sliver);
		Check(sliver==-5 && AdjustNow()==placed,"a model mostly off screen is refused and the placement kept");
		gViewX0=gViewX1=gViewY0=gViewY1=0;
		gViews[0]=keep;
	}
	if(argc>=5 && atoi(argv[3])>0 && atoi(argv[4])>0) {
		const bool side=argc>=8 && strcmp(argv[7],"side")==0;
		const bool expectRefusal = argc >= 8 && strcmp(argv[7], "reject") == 0;
		const bool expectFit = argc >= 8 && strcmp(argv[7], "accept") == 0;
		// A case may carry its own view slot, anchor and benchmark placement
		// in its metadata ("slot N", "anchor ax ay", "bench width x y turn");
		// without them, the Dafoe captures' values.
		int caseSlot=-1; double caseAnchor[2]={536.34082,784.979126}, bench[4]={};
		bool hasBench=false;
		// Cases saved by Auto Fit itself (Jef_Data\autofit_case\case.txt) also
		// carry the starting placement, rotation offset and fix, and
		// "palette 0": no palette over the canvas's left.
		double start[5]={1,1,0,0,0}, caseOff[2]={0,0}, caseFix=1;
		bool hasStart=false; int palette=1;
		{
			std::string metadata=argv[2]; metadata.replace(metadata.size()-4,4,".txt");
			if(FILE* meta=_wfopen(Widen(metadata.c_str()).c_str(),L"rb")) {
				char line[1024];
				while(fgets(line,sizeof line,meta)) {
					sscanf(line,"slot %d",&caseSlot);
					sscanf(line,"anchor %lf %lf",&caseAnchor[0],&caseAnchor[1]);
					if(sscanf(line,"bench %lf %lf %lf %lf",&bench[0],&bench[1],&bench[2],&bench[3])==4) hasBench=true;
					if(sscanf(line,"start %lf %lf %lf %lf %lf",&start[0],&start[1],&start[2],&start[3],&start[4])==5) hasStart=true;
					sscanf(line,"off %lf %lf",&caseOff[0],&caseOff[1]);
					sscanf(line,"fix %lf",&caseFix);
					sscanf(line,"palette %d",&palette);
				}
				fclose(meta);
			}
		}
		if (expectFit && !hasBench) return 2;
		const int replaySlot=caseSlot>=0?caseSlot:side?2:0;
		const int fw=atoi(argv[3]),fh=atoi(argv[4]),dw=fw*2,dh=fh*2;
		std::vector<float> saved(size_t(fw)*fh),full(size_t(dw)*dh);
		FILE* raw=_wfopen(Widen(argv[2]).c_str(),L"rb");
		const bool loaded=raw && fread(saved.data(),4,saved.size(),raw)==saved.size();
		if(raw) fclose(raw);
		Check(loaded,"saved ZBrush depth capture loaded read-only");
		if(loaded) {
			gKeyW=dw; gKeyH=dh; gKeyShare.resize(full.size());
			for(int y=0;y<dh;++y) for(int x=0;x<dw;++x) {
				full[y*dw+x]=saved[(y/2)*fw+x/2];
				gKeyShare[y*dw+x]=full[y*dw+x]==32608?255:0;
			}
			gOverlay={}; gOverlay.docW=dw; gOverlay.docH=dh;
			gActiveView=0; gViewAway=false;
			gDepth={}; gDepth.ok=true; gDepth.base=reinterpret_cast<uintptr_t>(full.data());
			gDepth.w=dw; gDepth.h=dh; gDepth.pitch=dw*4; gDepth.stride=4; gDepth.scale=1; gDepth.bg=32608;
			Check(AutoFitDepthReady(gOverlay),"real saved depth reads");
			if(argc>=7 && argv[5][0] && argv[6][0]) {
				View stored;
				FILE* shape=_wfopen(Widen(argv[5]).c_str(),L"rb");
				bool shapeOK=shape && fscanf(shape,"%d %d %lf %lf %lf",&stored.gw,&stored.gh,&stored.cell,&stored.u0,&stored.v0)==5 && fgetc(shape)=='\n';
				if(shapeOK) {
					stored.mask.resize(size_t(stored.gw)*stored.gh);
					shapeOK=fread(stored.mask.data(),1,stored.mask.size(),shape)==stored.mask.size();
				}
				if(shape) fclose(shape);
				Check(shapeOK,"actual saved Front outline loaded read-only");
				StartGdiplus();
				Gdiplus::Bitmap referenceImage(Widen(argv[6]).c_str());
				const bool imageOK=referenceImage.GetLastStatus()==Gdiplus::Ok;
				const struct { int w, h; } reference={int(referenceImage.GetWidth()),int(referenceImage.GetHeight())};
				Check(imageOK,"actual Front photo loaded read-only");
				if(shapeOK && imageOK) {
					gOverlay.visible=true;
					std::string metadata=argv[2]; metadata.replace(metadata.size()-4,4,".txt");
					FILE* meta=_wfopen(Widen(metadata.c_str()).c_str(),L"rb");
					bool cameraRead=false;
					if(meta) {
						char line[256];
						while(fgets(line,sizeof line,meta)) {
							if(sscanf(line,"pos %lf %lf",&gOverlay.px,&gOverlay.py)==2) cameraRead=true;
							sscanf(line,"zoom %lf",&gOverlay.ratio);
							sscanf(line,"doc %lf %lf",&gOverlay.docW,&gOverlay.docH);
						}
						fclose(meta);
					}
					Check(cameraRead,"actual captured camera position read from its metadata");
					gOverlay.ax=caseAnchor[0]; gOverlay.ay=caseAnchor[1];
					gActiveView=replaySlot;
					gViews[replaySlot]=stored; gViews[replaySlot].used=true; gViews[replaySlot].path=argv[6];
					gImgW=reference.w; gImgH=reference.h; gOverlayPath=argv[6];
					if (expectRefusal || expectFit) {
						// Use a real reference entry so the subject-mask fallback can run.
						gReferences[replaySlot].entries = {gViews[replaySlot]};
						gReferences[replaySlot].maskIds = {0};
					}
					for(size_t i=0;i<full.size();++i) gKeyShare[i]=full[i]==32608?255:0;
					if(palette) for(int y=0;y<dh;++y) for(int x=0;x<336;++x) gKeyShare[y*dw+x]=128;
					gOverlay.offX=caseOff[0]; gOverlay.offY=caseOff[1]; gOverlay.fix=caseFix;
					if(hasStart) {
						gOverlay.imgSX=start[0]; gOverlay.imgSY=start[1]; gOverlay.imgX=start[2]; gOverlay.imgY=start[3]; gOverlay.imgRot=start[4];
						printf("Starting placement: width %.3f%%, x %.3f, y %.3f, turn %.3f\n",100*start[0],start[2],start[3],start[4]);
					}
					const auto cameraBefore=gOverlay;
					const auto axesBefore=gTestCam;
					// Preserve exact production inputs for the small geometry-only
					// replay tool, without rereading or controlling ZBrush.
					if(AutoFitDepthReady(gOverlay)) {
						auto_fit_features::Field modelField,photoField;double step=0,q=0;
						Gdiplus::Bitmap source(ResolveImage(gOverlayPath).c_str());
						if(AutoFitFeatureModel(gOverlay,modelField,step) && AutoFitFeaturePhoto(source,photoField,q))
							if(FILE* fields=_wfopen((gDataFolder+L"geometry-input.bin").c_str(),L"wb")) {
								WriteFeatureField(fields,modelField);WriteFeatureField(fields,photoField);
								const double origin=(floor(step*gDepth.scale*.5)+.5)/gDepth.scale-step*.5;
								const double base=std::min(gOverlay.docW/gImgW,gOverlay.docH/gImgH);
								const double mapping[]={q,step,origin,base,gOverlay.ratio,gOverlay.px,gOverlay.py,gOverlay.ax,gOverlay.ay,gOverlay.docW,gOverlay.docH,gOverlay.imgRot};
								fwrite(mapping,sizeof mapping,1,fields);fclose(fields);
							}
					}
					const auto placementBefore = AdjustNow();
					const auto undoBefore = gViews[replaySlot].undo.size();
					const int result=AutoFitOnOverlay();
					Check(gOverlay.px==cameraBefore.px && gOverlay.py==cameraBefore.py && gOverlay.ratio==cameraBefore.ratio &&
						memcmp(&gTestCam,&axesBefore,sizeof axesBefore)==0,
						"Auto Fit leaves camera position, zoom and orientation unchanged");
					printf("Actual reference fit result %d, width %.3f%%, x %.3f, y %.3f, turn %.3f\n",result,
						100*gOverlay.imgSX,gOverlay.imgX,gOverlay.imgY,gOverlay.imgRot);
					if (expectRefusal) {
						Check(result == -11 && AdjustNow() == placementBefore && gViews[replaySlot].undo.size() == undoBefore,
							"ambiguous reference is refused without applying placement or adding an undo step");
						printf("%d failures\n", failures);
						return failures ? 1 : 0;
					}
					if(hasBench) {
						// The case's own benchmark. Refusing is acceptable; applying
						// a placement away from it is not.
						const double scaleError=fabs(gOverlay.imgSX-bench[0])*100;
						const double xError=fabs(gOverlay.imgX-bench[1])*gOverlay.ratio;
						const double yError=fabs(gOverlay.imgY-bench[2])*gOverlay.ratio;
						const double turnError=fabs(gOverlay.imgRot-bench[3]);
						printf("Case benchmark error: scale %.4f percentage points, x %.3f document pixels, y %.3f document pixels, turn %.4f degrees\n",
							scaleError,xError,yError,turnError);
						const bool near = scaleError<2 && xError<4 && yError<4 && turnError<1;
						Check(result == 1 ? near : !expectFit,
							expectFit ? "case: Auto Fit applies the benchmark placement" : "case: Auto Fit lands near the benchmark or refuses");
						// From rough starting placements (a user's first drag): near
						// the benchmark, or refused, or left where it was.
						const double starts[][4]={{1.08,15,-10,2},{.92,-15,10,-2},{1.15,-30,25,0},{.85,40,-30,3},{1.3,80,60,-5}};
						for(const auto& p:starts) {
							gOverlay.imgSX=gOverlay.imgSY=bench[0]*p[0];
							gOverlay.imgX=bench[1]+p[1]/gOverlay.ratio; gOverlay.imgY=bench[2]+p[2]/gOverlay.ratio; gOverlay.imgRot=bench[3]+p[3];
							const auto start=AdjustNow();
							const int r=AutoFitOnOverlay();
							const double se=fabs(gOverlay.imgSX-bench[0])*100,xe=fabs(gOverlay.imgX-bench[1])*gOverlay.ratio,
								ye=fabs(gOverlay.imgY-bench[2])*gOverlay.ratio,te=fabs(gOverlay.imgRot-bench[3]);
							const bool near=se<2 && xe<4 && ye<4 && te<1, stayed=AdjustNow()==start;
							printf("Start %+.0f%% %+.0f %+.0f %+.0f: result %d, error %.3f pts %.2f %.2f px %.3f deg%s\n",(p[0]-1)*100,p[1],p[2],p[3],r,se,xe,ye,te,
								near?" (near)":stayed?" (unchanged)":" (MOVED AWAY)");
							Check(expectFit ? r == 1 && near : r != 1 || near || stayed,
								expectFit ? "case: Auto Fit applies the benchmark from a rough start" :
								"case: from a rough start Auto Fit lands near the benchmark, refuses, or leaves the image");
						}
						printf("%d failures\n",failures);
						return failures?1:0;
					}
					Check(result==1,"full Auto Fit succeeds on actual cropped ZBrush depth, saved outline and Front photo");
					if(side) {
						const double scaleError=fabs(gOverlay.imgSX*100-122.4748);
						const double xError=fabs(gOverlay.imgX-114.7241)*gOverlay.ratio;
						const double yError=fabs(gOverlay.imgY+87.7699)*gOverlay.ratio;
						const double turnError=fabs(gOverlay.imgRot+4.1757);
						printf("Side benchmark error: scale %.4f percentage points, x %.3f document pixels, y %.3f document pixels, turn %.4f degrees\n",
							scaleError,xError,yError,turnError);
						Check(result==1 && scaleError<.5 && xError<1 && yError<1 && turnError<.3,
							"side reference matches the supplied manual benchmark within 0.5 percent scale, 1 projected document pixel and 0.3 degree");
					} else {
					Check(result==1 && gOverlay.imgSX>1.2 && gOverlay.imgSX<1.45 && gOverlay.imgY<-35 &&
						gOverlay.imgY>-100 && gOverlay.imgRot>1 && gOverlay.imgRot<8,
						"actual reference fit stays near the earlier manual alignment rather than the bad silhouette fit");
					// X/Y sliders use anchored model coordinates. Compare their
					// projected document pixels so this accuracy bound is the
					// same visible displacement at every camera zoom.
					Check(result==1 && fabs(gOverlay.imgSX*100-129.4734)<.5 && fabs(gOverlay.imgX-20.87)*gOverlay.ratio<1 &&
						fabs(gOverlay.imgY+67.90)*gOverlay.ratio<1 && fabs(gOverlay.imgRot-4.978)<.3,
						"actual reference matches the benchmark within 0.5 percent scale, 1 projected document pixel and 0.3 degree");
					}
					const auto canonical=AdjustNow();
					gOverlay.offX=287.35; gOverlay.offY=340.80; gOverlay.fix=1.0123;
					gOverlay.imgSX=canonical.sx/gOverlay.fix; gOverlay.imgSY=canonical.sy/gOverlay.fix;
					gOverlay.imgX=gOverlay.ax+gOverlay.offX+(gOverlay.docW*.5+canonical.x-gOverlay.ax)/gOverlay.fix-gOverlay.docW*.5;
					gOverlay.imgY=gOverlay.ay+gOverlay.offY+(gOverlay.docH*.5+canonical.y-gOverlay.ay)/gOverlay.fix-gOverlay.docH*.5;
					const int compensated=AutoFitOnOverlay();
					printf("Compensated reference fit result %d, width %.3f%%, x %.3f, y %.3f, turn %.3f\n",compensated,
						100*gOverlay.imgSX,gOverlay.imgX,gOverlay.imgY,gOverlay.imgRot);
					Check(compensated==1 && fabs(gOverlay.imgSX-canonical.sx)<.002 && fabs(gOverlay.imgX-canonical.x)<.3 &&
						fabs(gOverlay.imgY-canonical.y)<.3 && fabs(gOverlay.imgRot-canonical.rot)<.15 &&
						gOverlay.offX==0 && gOverlay.offY==0 && gOverlay.fix==1,
						"full Auto Fit with the logged large offset produces the same canonical placement");
					const auto fitted=AdjustNow();
					gViewAway=true; ViewTickCodes({kViewCodes[replaySlot]});
					Check(AdjustNow()==fitted && gOverlay.offX==0 && gOverlay.offY==0 && gOverlay.fix==1,
						"full fitted placement survives a same-view snap unchanged");
					Gdiplus::Bitmap unrelated(reference.w,reference.h,PixelFormat24bppRGB);
					Gdiplus::Rect badRect(0,0,reference.w,reference.h); Gdiplus::BitmapData badBits;
					bool noiseOK=unrelated.LockBits(&badRect,Gdiplus::ImageLockModeWrite,PixelFormat24bppRGB,&badBits)==Gdiplus::Ok;
					if(noiseOK) {
						unsigned random=123456789;
						for(int y=0;y<reference.h;++y) for(int x=0;x<reference.w;++x) {
							random=random*1664525u+1013904223u;
							auto pixel=static_cast<unsigned char*>(badBits.Scan0)+y*badBits.Stride+3*x;
							pixel[0]=pixel[1]=pixel[2]=32+static_cast<unsigned char>((random>>24)*.75);
						}
						unrelated.UnlockBits(&badBits);
						noiseOK=WritePng(gDataFolder+L"unrelated-reference.png",unrelated);
					}
					Check(noiseOK,"unrelated reference saved only in test scratch folder");
					if(noiseOK) {
						gOverlayPath=Utf8(gDataFolder+L"unrelated-reference.png");gViews[replaySlot].path=gOverlayPath;
						const auto undoCount=gViews[replaySlot].undo.size();
						const int rejected=AutoFitOnOverlay();
						Check(rejected==-7 && AdjustNow()==fitted && gViews[replaySlot].undo.size()==undoCount,
							"unrelated image is rejected without moving the reference or adding an undo step");
					}
				}
			}
		}
	}
	printf("%d failures\n",failures);
	return failures?1:0;
}
