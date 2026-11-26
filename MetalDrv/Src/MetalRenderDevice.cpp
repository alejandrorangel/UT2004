// SDLDrv creates the window with SDL_WINDOW_METAL when the device asks for BLIT_Metal, and the
// device puts a CAMetalLayer on it. See MetalDrv.h for what is still to port from OpenGLDrv.

#include "MetalDrv.h"

IMPLEMENT_CLASS(UMetalRenderDevice);

UMetalRenderDevice::UMetalRenderDevice()
:	RenderInterface(this)
{
	Backend			= NULL;
	LockedViewport	= NULL;
	FrameBegun		= 0;
	SupportsBC		= 0;
	DrawableWidth	= DrawableHeight = 1;
	FrameCount		= 0;
	QuadIndices		= NULL;
	appMemzero(&World,sizeof(World));
	PrevWorldToCamera = FMatrix::Identity;
	PrevProj = FPlane(1,1,0,0);
	PrevViewValid = FrameViewValid = OcclusionHistoryValid = IndirectHistoryValid = ScatterHistoryValid = 0;
	ShadowAtlas = SunShadow = NULL;
}

void UMetalRenderDevice::StaticConstructor()
{
	new(GetClass(),TEXT("UseVSync"),		RF_Public)UBoolProperty(CPP_PROPERTY(UseVSync),			TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("ReduceMouseLag"),	RF_Public)UBoolProperty(CPP_PROPERTY(ReduceMouseLag),	TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("Antialiasing"),	RF_Public)UBoolProperty(CPP_PROPERTY(Antialiasing),		TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("ResolutionScale"),	RF_Public)UIntProperty(CPP_PROPERTY(ResolutionScale),	TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("AmbientOcclusion"),RF_Public)UBoolProperty(CPP_PROPERTY(AmbientOcclusion),	TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("ContactShadows"),	RF_Public)UBoolProperty(CPP_PROPERTY(ContactShadows),	TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("ScreenSpaceReflections"),RF_Public)UBoolProperty(CPP_PROPERTY(ScreenSpaceReflections),TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("GlobalIllumination"),RF_Public)UBoolProperty(CPP_PROPERTY(GlobalIllumination),TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("VolumetricFog"),	RF_Public)UBoolProperty(CPP_PROPERTY(VolumetricFog),	TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("DepthOfField"),	RF_Public)UBoolProperty(CPP_PROPERTY(DepthOfField),		TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("HeatHaze"),		RF_Public)UBoolProperty(CPP_PROPERTY(HeatHaze),			TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("Upscaling"),		RF_Public)UBoolProperty(CPP_PROPERTY(Upscaling),		TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("TemporalUpscaling"),RF_Public)UBoolProperty(CPP_PROPERTY(TemporalUpscaling),TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("RenderThread"),	RF_Public)UBoolProperty(CPP_PROPERTY(RenderThread),		TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("DefaultTexMipBias"),RF_Public)UFloatProperty(CPP_PROPERTY(DefaultTexMipBias),TEXT("Options"),0);
	// This runs on the default object before the config loads, so inis without the keys get these.
	// Offline play has no frame rate cap, so without vsync the GPU draws frames the display never shows.
	UseVSync = 1;
	ReduceMouseLag = 1;
	Antialiasing = AmbientOcclusion = ContactShadows = ScreenSpaceReflections = GlobalIllumination = VolumetricFog = DepthOfField = HeatHaze = Upscaling = 1;
	RenderThread = 1;
	// About half the pixels, which MetalFX scales up close to the native look for half the work of every effect.
	ResolutionScale = 67;
}

UBOOL UMetalRenderDevice::Init()
{
	guard(UMetalRenderDevice::Init);

	// The shaders give the engine D3D conventions, see GLSLVertexShader.
	GIsOpenGL = 0;

	SupportsCubemaps				= 1;
	SupportsZBIAS					= 1;
	SupportsRenderToTextureRGBA8888	= 1;
	SupportsRenderToTextureRGB565	= 0;
	SupportsRenderToTextureNPOT		= 1;
	return 1;

	unguard;
}

UBOOL UMetalRenderDevice::SetRes(UViewport* Viewport,INT NewX,INT NewY,UBOOL Fullscreen,INT ColorBytes,UBOOL bSaveSize)
{
	guard(UMetalRenderDevice::SetRes);

	if( LockedViewport )
		appErrorf(TEXT("Can't change resolution while render device is locked!"));
	if( appStricmp(Viewport->GetClass()->GetName(),TEXT("SDLViewport")) != 0 )
	{
		debugf(TEXT("MetalDrv: Needs the SDL viewport of ut2004-bin"));
		return 0;
	}
	if( !Viewport->ResizeViewport((Fullscreen ? BLIT_Fullscreen : 0) | BLIT_Metal,NewX,NewY,bSaveSize) )
		return 0;

	if( !Backend )
	{
		ANSICHAR Name[256] = "";
		// -metalcapture=N writes a GPU trace of frame N, like the METALCAPTURE command. Both need MTL_CAPTURE_ENABLED=1.
		CaptureFrame = 0;
		Parse(appCmdLine(),TEXT("METALCAPTURE="),CaptureFrame);
		Backend = MetalCreate((SDL_Window*)Viewport->GetWindow(),Name,sizeof(Name));
		if( !Backend )
		{
			debugf(NAME_Warning,TEXT("MetalDrv: No Metal view on the window: %s"),appFromAnsi(SDL_GetError()));
			return 0;
		}
		GpuName		= appFromAnsi(Name);
		SupportsBC			= MetalSupportsBC(Backend);
		SupportsUpscaling	= MetalSupportsUpscaling(Backend);
		SupportsTemporalUpscaling = MetalSupportsTemporalUpscaling(Backend);
		debugf(TEXT("MetalDrv: %s, BC textures %i, MetalFX %i"),*GpuName,SupportsBC,SupportsUpscaling);
		// Beside OpenGLDrv's, in the folder the game writes to: the home folder's or, with -nohomedir, the install's.
		FString Base = GFileManager->CalcHomeDir();
		if( Base.Right(1) != PATH_SEPARATOR )
			Base += PATH_SEPARATOR;
		ShaderCacheDirectory = Base + TEXT("..") PATH_SEPARATOR TEXT("ShaderCache") PATH_SEPARATOR TEXT("Metal");
		MetalSetCacheDirectory(Backend,appToAnsi(*ShaderCacheDirectory));
		StartPostProgram(Composite,"Composite",GLSLCompositeFragmentShader,1);
		StartPostProgram(Occlusion,"Occlusion",GLSLOcclusionFragmentShader);
		StartPostProgram(OcclusionResolve,"Occlusion history",GLSLOcclusionResolveFragmentShader);
		StartPostProgram(Indirect,"Indirect light",GLSLIndirectFragmentShader);
		StartPostProgram(Resolve,"History",GLSLResolveFragmentShader);
		StartPostProgram(Volumetric,"Volumetric fog",GLSLVolumetricFragmentShader);
		StartPostProgram(DepthOfFieldPass,"Depth of field",GLSLDepthOfFieldFragmentShader,1);
		StartPostProgram(OverlayPass,"Overlay",GLSLOverlayFragmentShader,1);
		StartPostProgram(CopyPass,"Copy",GLSLCopyFragmentShader,1);
		StartPostProgram(MotionPass,"Motion vectors",GLSLMotionFragmentShader);
	}
	MetalSetPresentMode(Backend,UseVSync != 0,ReduceMouseLag != 0);
	MetalSetRenderThread(Backend,RenderThread != 0);
	Viewport->PendingFrame = 0;
	return 1;

	unguard;
}

void UMetalRenderDevice::Exit(UViewport* Viewport)
{
	guard(UMetalRenderDevice::Exit);
	if( Backend )
	{
		Flush(Viewport);
		if( QuadIndices )
			MetalReleaseBuffer(QuadIndices);
		QuadIndices = NULL;
		DestroyWorld();
		DestroyPostTargets();
		if( ShadowAtlas )
			MetalReleaseTexture(ShadowAtlas);
		if( SunShadow )
			MetalReleaseTexture(SunShadow);
		ShadowAtlas = SunShadow = NULL;
		FlushShadows();
		FMetalPostProgram* Posts[] = { &Composite, &Occlusion, &OcclusionResolve, &Indirect, &Resolve, &Volumetric, &DepthOfFieldPass, &OverlayPass, &CopyPass, &MotionPass };
		for( INT i=0; i<ARRAY_COUNT(Posts); i++ )
		{
			if( Posts[i]->Program )
				MetalReleaseProgram(Posts[i]->Program);
			if( Posts[i]->Direct )
				MetalReleaseProgram(Posts[i]->Direct);
			Posts[i]->Program = Posts[i]->Direct = NULL;
		}
		MetalDestroy(Backend);
		Backend = NULL;
	}
	unguard;
}

void UMetalRenderDevice::Flush(UViewport* Viewport)
{
	guard(UMetalRenderDevice::Flush);

	if( Backend )
	{
		MetalWaitIdle(Backend);
		MetalSaveCache(Backend);
	}

	TArray<FMetalResource*> All;
	for( TMap<QWORD,FMetalResource*>::TIterator It(Resources); It; ++It )
		All.AddItem(It.Value());
	for( INT i=0; i<All.Num(); i++ )
		delete All(i);

	for( TMap<DWORD,FMetalProgramEntry*>::TIterator It(Programs); It; ++It )
		for( FMetalProgramEntry* Entry = It.Value(), *Next; Entry; Entry = Next )
		{
			Next = Entry->NextSameHash;
			if( Entry->Program )
				MetalReleaseProgram(Entry->Program);
			delete Entry;
		}
	Programs.Empty();

	// The base state outlives frames, drop what it points at.
	FMetalRenderInterface::FSavedState& Base = RenderInterface.SavedStates[0];
	Base.Material.Reset();
	Base.Lightmap		= NULL;
	Base.NumStreams		= 0;
	Base.IndexBuffer	= NULL;

	PrecacheOnFlip = 1;

	unguard;
}

FMetalBuffer* UMetalRenderDevice::SmoothStream(FVertexStream* Source)
{
	// Kept beside the original under an id no engine resource has.
	QWORD				Id = Source->GetCacheId() | ((QWORD)1 << 63);
	FMetalVertexStream*	Stream = (FMetalVertexStream*)GetCachedResource(Id);
	if( !Stream )
		Stream = new FMetalVertexStream(this,Id);
	if( Stream->Buffer && Stream->CachedRevision == Source->GetRevision() )
		return Stream->Buffer;

	FVertexComponent Components[MAX_VERTEX_COMPONENTS];
	INT NumComponents = Source->GetComponents(Components), Stride = Source->GetStride(), Position = INDEX_NONE, Normal = INDEX_NONE, Offset = 0;
	for( INT i=0; i<NumComponents; i++ )
	{
		if( Components[i].Function == FVF_Position )
			Position = Offset;
		if( Components[i].Function == FVF_Normal )
			Normal = Offset;
		Offset += Components[i].Type == CT_Color ? 4 : (4 - Components[i].Type) * sizeof(FLOAT);
	}

	TArray<BYTE> Data;
	Data.Add(Source->GetSize());
	if( Data.Num() )
		Source->GetStreamData(&Data(0));
	if( Position != INDEX_NONE && Normal != INDEX_NONE )
	{
		TMap<DWORD,FVector> Sums;
		for( INT Pass=0; Pass<2; Pass++ )
			for( INT i=0; i+Stride<=Data.Num(); i+=Stride )
			{
				FVector&	N = *(FVector*)&Data(i + Normal);
				DWORD		Hash = appMemCrc(&Data(i + Position),sizeof(FVector));
				FVector*	Sum = Sums.Find(Hash);
				if( Pass == 0 )
				{
					if( Sum )
						*Sum += N;
					else
						Sums.Set(Hash,N);
				}
				// Opposed normals cancel out and leave no direction.
				else if( Sum && Sum->SizeSquared() > 0.01f )
					N = Sum->SafeNormal();
			}
	}

	if( Stream->Buffer )
		MetalReleaseBuffer(Stream->Buffer);
	Stream->Buffer			= MetalCreateBuffer(Backend,Data.Num());
	Stream->Size			= Data.Num();
	Stream->CachedRevision	= Source->GetRevision();
	if( Data.Num() )
		appMemcpy(MetalBufferContents(Stream->Buffer),&Data(0),Data.Num());
	return Stream->Buffer;
}

FMetalResource* UMetalRenderDevice::GetCachedResource(QWORD CacheId)
{
	FMetalResource** Found = Resources.Find(CacheId);
	return Found ? *Found : NULL;
}

void UMetalRenderDevice::FlushResource(QWORD CacheId)
{
	delete GetCachedResource(CacheId);
}

UBOOL UMetalRenderDevice::ResourceCached(QWORD CacheId)
{
	return GetCachedResource(CacheId) != NULL;
}

UBOOL UMetalRenderDevice::Exec(const TCHAR* Cmd,FOutputDevice& Ar)
{
	// TEMPORAL toggles MetalFX's temporal scaler, not saved.
	if( ParseCommand(&Cmd,TEXT("TEMPORAL")) )
	{
		TemporalUpscaling = !TemporalUpscaling;
		Ar.Logf(TEXT("Temporal upscaling %s"),TemporalUpscaling ? TEXT("on") : TEXT("off"));
		return 1;
	}
	// RENDERTHREAD toggles the render thread, not saved.
	if( ParseCommand(&Cmd,TEXT("RENDERTHREAD")) )
	{
		RenderThread = !RenderThread;
		if( Backend )
			MetalSetRenderThread(Backend,RenderThread != 0);
		Ar.Logf(TEXT("Render thread %s"),RenderThread ? TEXT("on") : TEXT("off"));
		return 1;
	}
	// METALCAPTURE writes the next frame as a GPU trace for Xcode, next to the screenshots.
	if( ParseCommand(&Cmd,TEXT("METALCAPTURE")) )
	{
		if( !Backend )
			return 1;
		FString Base = GFileManager->CalcHomeDir();
		if( Base.Right(1) != PATH_SEPARATOR )
			Base += PATH_SEPARATOR;
		FString Directory = Base + TEXT("..") PATH_SEPARATOR TEXT("ScreenShots");
		GFileManager->MakeDirectory(*Directory,1);
		INT Year, Month, DayOfWeek, Day, Hour, Min, Sec, MSec;
		appSystemTime(Year,Month,DayOfWeek,Day,Hour,Min,Sec,MSec);
		FString Path = Directory * FString::Printf(TEXT("UT2004-%04i%02i%02i-%02i%02i%02i.gputrace"),Year,Month,Day,Hour,Min,Sec);
		ANSICHAR Error[512] = "";
		if( MetalCaptureFrame(Backend,appToAnsi(*Path),Error,sizeof(Error)) )
			Ar.Logf(TEXT("The next frame goes to %s"),*Path);
		else
			Ar.Logf(TEXT("No GPU trace: %s"),appFromAnsi(Error));
		return 1;
	}
	return 0;
}

FRenderInterface* UMetalRenderDevice::Lock(UViewport* Viewport,BYTE* HitData,INT* HitSize)
{
	guard(UMetalRenderDevice::Lock);

	INT Width = 0, Height = 0;
	FrameBegun = Backend && MetalBeginFrame(Backend,&Width,&Height);
	if( CaptureFrame && FrameCount + 1 == CaptureFrame )
		Exec(TEXT("METALCAPTURE"),*GLog);
	// A frame that draws no world, like a loading screen, leaves the previous view outdated.
	PrevViewValid	= FrameViewValid;
	FrameViewValid	= 0;
	if( FrameBegun )
	{
		DrawableWidth	= Width;
		DrawableHeight	= Height;
		FrameCount++;
		// Window resizes and the menu's settings reach the device without SetRes.
		INT Scale = Clamp(ResolutionScale,50,100);
		// Eight points of the Halton sequence in bases 2 and 3 cover the pixel evenly before they repeat.
		TemporalActive = TemporalUpscaling && SupportsTemporalUpscaling;
		// The motion target sits behind the other two, which the temporal scaler needs as well.
		CreateWorld((Width * Scale + 99) / 100,(Height * Scale + 99) / 100,Antialiasing ? 4 : 0,(ScreenSpaceReflections || GlobalIllumination || TemporalActive) ? MET_Max : 0,TemporalActive);
		Exchange(RenderInterface.Transforms,RenderInterface.PrevTransforms);
		RenderInterface.Transforms.Empty();
		JitterX = JitterY = 0.f;
		if( TemporalActive )
		{
			INT Index = FrameCount % 8 + 1;
			FLOAT H2 = 0.f, H3 = 0.f, F = 0.5f;
			for( INT i=Index; i; i/=2, F*=0.5f )
				H2 += F * (i % 2);
			F = 1.f / 3.f;
			for( INT i=Index; i; i/=3, F/=3.f )
				H3 += F * (i % 3);
			JitterX = H2 - 0.5f;
			JitterY = H3 - 0.5f;
		}
	}
	LockedViewport = Viewport;
	RenderInterface.Locked(Viewport);
	return &RenderInterface;

	unguard;
}

void UMetalRenderDevice::Unlock(FRenderInterface* RI)
{
	RenderInterface.Unlocked();
	// The loading screen covers the builds the precache started, so the first frame has the whole level.
	if( LockedViewport && LockedViewport->Precaching )
		for( TMap<DWORD,FMetalProgramEntry*>::TIterator It(Programs); It; ++It )
			for( FMetalProgramEntry* Entry = It.Value(); Entry; Entry = Entry->NextSameHash )
				ProgramReady(Entry,1);
	LockedViewport = NULL;
}

void UMetalRenderDevice::Present(UViewport* Viewport)
{
	guard(UMetalRenderDevice::Present);
	if( FrameBegun )
		MetalEndFrame(Backend);
	FrameBegun = 0;
	unguard;
}

// The drawable is gone once presented, so the frame is drawn again with a copy kept. Screenshots come
// between frames, a frame that is being drawn cannot be drawn again and reads as black.
void UMetalRenderDevice::ReadPixels(UViewport* Viewport,FColor* Pixels,UBOOL Flipped)
{
	guard(UMetalRenderDevice::ReadPixels);

	if( !Viewport || !Pixels )
		return;
	INT Width = Viewport->SizeX, Height = Viewport->SizeY;
	appMemzero(Pixels,Width * Height * sizeof(FColor));
	if( !Backend || LockedViewport )
		return;
	MetalRequestCapture(Backend);
	Viewport->Repaint(1);
	INT CaptureWidth, CaptureHeight;
	const BYTE* Capture;
	if( !MetalTakeCapture(Backend,&CaptureWidth,&CaptureHeight,&Capture) || CaptureWidth <= 0 || CaptureHeight <= 0 )
		return;
	// The drawable has more pixels than the viewport on a Retina display. Both are BGRA, rows top down.
	for( INT Y=0; Y<Height; Y++ )
	{
		const BYTE*	Row = Capture + (SIZE_T)(Y * CaptureHeight / Height) * CaptureWidth * 4;
		FColor*		Out = &Pixels[(Flipped ? Height - 1 - Y : Y) * Width];
		for( INT X=0; X<Width; X++ )
			appMemcpy(&Out[X],Row + (X * CaptureWidth / Width) * 4,4);
	}

	unguard;
}

void UMetalRenderDevice::CreateWorld(INT Width,INT Height,INT Samples,INT Extra,UBOOL Velocity)
{
	if( World.Color && World.Width == Width && World.Height == Height && World.Samples == Samples && (World.Extra[0] != NULL) == (Extra > 0) && (World.Velocity != NULL) == (Velocity != 0) )
		return;
	DestroyWorld();
	World.Width		= Width;
	World.Height	= Height;
	World.Samples	= Samples;
	World.Color		= MetalCreateTarget(Backend,MPF_BGRA8,Width,Height,1);
	World.Depth		= MetalCreateTarget(Backend,MPF_Depth,Width,Height,1);
	if( Samples )
	{
		World.MultisampleColor	= MetalCreateTarget(Backend,MPF_BGRA8,Width,Height,Samples);
		World.MultisampleDepth	= MetalCreateTarget(Backend,MPF_Depth,Width,Height,Samples);
	}
	for( INT i=0; i<Extra && i<MET_Max; i++ )
	{
		World.Extra[i] = MetalCreateTarget(Backend,MPF_RGBA8,Width,Height,1);
		if( Samples )
			World.MultisampleExtra[i] = MetalCreateTarget(Backend,MPF_RGBA8,Width,Height,Samples);
	}
	if( Velocity )
	{
		World.Velocity = MetalCreateTarget(Backend,MPF_RGBA16F,Width,Height,1);
		if( Samples )
			World.MultisampleVelocity = MetalCreateTarget(Backend,MPF_RGBA16F,Width,Height,Samples);
	}
}

void UMetalRenderDevice::DestroyWorld()
{
	FMetalTexture* Textures[] = { World.Color, World.Depth, World.MultisampleColor, World.MultisampleDepth, World.Extra[0], World.Extra[1], World.MultisampleExtra[0], World.MultisampleExtra[1], World.Velocity, World.MultisampleVelocity };
	for( INT i=0; i<ARRAY_COUNT(Textures); i++ )
		if( Textures[i] )
			MetalReleaseTexture(Textures[i]);
	appMemzero(&World,sizeof(World));
}

void UMetalRenderDevice::CreatePostTarget(FMetalPostTarget& Target,INT Width,INT Height,INT Format)
{
	if( Target.Texture && Target.Width == Width && Target.Height == Height && Target.Format == Format )
		return;
	if( Target.Texture )
		MetalReleaseTexture(Target.Texture);
	Target.Texture	= MetalCreateTarget(Backend,(EMetalPixelFormat)Format,Width,Height,1);
	Target.Width	= Width;
	Target.Height	= Height;
	Target.Format	= Format;
}

void UMetalRenderDevice::DestroyPostTargets()
{
	FMetalPostTarget* Targets[] = { &OcclusionTarget, &OcclusionHistory[0], &OcclusionHistory[1], &IndirectTarget, &IndirectHistory[0], &IndirectHistory[1],
		&ScatteringTarget, &ScatterHistory[0], &ScatterHistory[1], &FocusTarget, &OverlayTarget, &ScaledTarget, &MotionTarget };
	for( INT i=0; i<ARRAY_COUNT(Targets); i++ )
	{
		if( Targets[i]->Texture )
			MetalReleaseTexture(Targets[i]->Texture);
		*Targets[i] = FMetalPostTarget();
	}
	OcclusionHistoryValid = IndirectHistoryValid = ScatterHistoryValid = 0;
}

void UMetalRenderDevice::FlushShadows()
{
	Fog.Flush();
	OcclusionHistoryValid = ScatterHistoryValid = IndirectHistoryValid = 0;
}

void UMetalRenderDevice::UploadShadowRow(INT X,INT Y,const FLOAT* Row)
{
	MetalUploadFloats(ShadowAtlas,X,Y,FOG_TILE,1,Row);
}

void UMetalRenderDevice::UploadSunMap(const FLOAT* Texels)
{
	MetalUploadFloats(SunShadow,0,0,FOG_SUN_SIZE,FOG_SUN_SIZE,Texels);
}

const FGLSLFogLights* UMetalRenderDevice::PickFogLights(UViewport* Viewport,const FMatrix& ViewWorldToCamera,const FMatrix& ViewCameraToScreen,const FPlane& ViewFog)
{
	if( !ShadowAtlas )
	{
		const INT Size = FOG_ATLAS_TILES * FOG_TILE;
		ShadowAtlas = MetalCreateTexture(Backend,0,MPF_R16F,Size,Size,1);
		// Unfinished tiles are sampled with no weight, they must not hold NaNs.
		TArray<FLOAT> Clear;
		Clear.Add(Size * Size);
		for( INT i=0; i<Clear.Num(); i++ )
			Clear(i) = 1.f;
		MetalUploadFloats(ShadowAtlas,0,0,Size,Size,&Clear(0));
		// Positions along the sun's axis need full precision, the shader fetches texels unfiltered.
		SunShadow = MetalCreateTexture(Backend,0,MPF_R32F,FOG_SUN_SIZE,FOG_SUN_SIZE,1);
		MetalUploadFloats(SunShadow,0,0,FOG_SUN_SIZE,FOG_SUN_SIZE,Fog.SunTexels);
	}
	return Fog.PickFogLights(*this,Viewport,ViewWorldToCamera,ViewCameraToScreen,ViewFog);
}

void UMetalRenderDevice::DrawFullscreen(FMetalPostProgram& P,FMetalTexture* Target,INT Width,INT Height,const FMetalPostInput* Inputs,INT NumInputs,UBOOL Over)
{
	static FMetalDraw D;
	appMemzero(&D,sizeof(D));
	D.Program		= !Target && P.Direct ? P.Direct : P.Program;
	MetalSetPassName(Backend,P.Name);
	D.Primitive		= MP_Triangles;
	D.Count			= 3;
	D.Uniforms		= P.Uniforms.Num() ? &P.Uniforms(0) : NULL;
	D.UniformSize	= P.Uniforms.Num();
	for( INT i=0; i<NumInputs; i++ )
	{
		INT Slot = P.Slot(Inputs[i].Name);
		if( Slot == INDEX_NONE || !Inputs[i].Texture )
			continue;
		UBOOL Nearest = strcmp(Inputs[i].Name,"Depth") == 0 || strcmp(Inputs[i].Name,"SunMap") == 0;
		D.Textures[Slot]		= Inputs[i].Texture;
		D.SamplerFlags[Slot]	= GSF_ClampU | GSF_ClampV | (Nearest ? GSF_Nearest : 0);
		D.NumTextures			= Max(D.NumTextures,Slot + 1);
	}
	D.Viewport[2]	= Width;
	D.Viewport[3]	= Height;
	D.DepthFar		= 1.f;
	D.Blend			= Over != 0;
	D.SrcBlend		= GB_One;
	D.DstBlend		= GB_OneMinusSrcAlpha;
	if( Target )
	{
		FMetalTarget T;
		appMemzero(&T,sizeof(T));
		T.NumColors	= 1;
		T.Color[0]	= Target;
		MetalSetTarget(Backend,&T);
	}
	else
		MetalSetTarget(Backend,NULL);
	MetalDraw(Backend,&D);
}

FMetalTexture* UMetalRenderDevice::Accumulate(FMetalPostProgram& P,FMetalPostTarget& Input,FMetalPostTarget History[2],UBOOL& Valid,INT Format,const FPlane& Proj,const FMatrix& Reproject)
{
	FMetalPostTarget &Resolved = History[FrameCount & 1], &Previous = History[~FrameCount & 1];
	for( INT i=0; i<2; i++ )
		if( History[i].Width != Input.Width || History[i].Height != Input.Height || History[i].Format != Format )
		{
			CreatePostTarget(History[i],Input.Width,Input.Height,Format);
			Valid = 0;
		}
	P.Set("Proj",Proj);
	P.Set("PrevProj",PrevProj);
	P.Set("Reproject",&Reproject.M[0][0],sizeof(FMatrix));
	P.Set("HistoryWeight",Valid ? 0.9f : 0.f);
	FMetalPostInput Inputs[] = { { "Frame", Input.Texture }, { "History", Previous.Texture }, { "Depth", World.Depth } };
	DrawFullscreen(P,Resolved.Texture,Resolved.Width,Resolved.Height,Inputs,ARRAY_COUNT(Inputs));
	Valid = 1;
	return Resolved.Texture;
}

// As OpenGLDrv's PostProcess, with the passes ported so far: ambient occlusion and contact shadows from the
// depth, then the composite, which scales the world to the drawable and applies the gamma, so it works
// without OS gamma ramps and leaves the HUD and menus alone.
void UMetalRenderDevice::PostProcess(UBOOL ViewValid,const FPlane& Light,FLOAT Gamma,FLOAT FocusDistance,const FGLSLFogLights* FogLights,const FPlane* Blasts)
{
	guard(UMetalRenderDevice::PostProcess);

	FMetalPostProgram* Needed[] = { &Composite, &Occlusion, &OcclusionResolve, &Indirect, &Resolve, &Volumetric, &DepthOfFieldPass, &OverlayPass, &CopyPass, &MotionPass };
	for( INT i=0; i<ARRAY_COUNT(Needed); i++ )
		if( !Needed[i]->Program || MetalProgramReady(Needed[i]->Program,1) != 1 || (Needed[i]->Direct && MetalProgramReady(Needed[i]->Direct,1) != 1) )
			return;
	FMetalRenderInterface&	RI = RenderInterface;
	FMatrix					CameraToScreen = RI.ViewCameraToScreen,
							WorldToCamera = RI.ViewWorldToCamera,
							Reproject = WorldToCamera.Inverse() * PrevWorldToCamera;
	FPlane	Proj(CameraToScreen.M[0][0] ? 1.f / CameraToScreen.M[0][0] : 1.f,CameraToScreen.M[1][1] ? 1.f / CameraToScreen.M[1][1] : 1.f,CameraToScreen.M[2][2],CameraToScreen.M[3][2]);
	UBOOL	DepthPasses = ViewValid && (AmbientOcclusion || ContactShadows),
			Reflections = ViewValid && ScreenSpaceReflections && World.Extra[MET_Reflection],
			Bounce = ViewValid && GlobalIllumination && World.Extra[MET_Albedo];
	FVector	Up = WorldToCamera.TransformNormal(FVector(0,0,1)).SafeNormal();
	FPlane	ViewFog = RenderInterface.ViewFog;
	ViewFog.W = VolumetricFog ? 1.f : 0.f;

	FMetalTexture* OcclusionTexture = World.Color;
	if( DepthPasses )
	{
		CreatePostTarget(OcclusionTarget,(World.Width + 1) / 2,(World.Height + 1) / 2,MPF_RG8);
		FPlane Strength(AmbientOcclusion ? 1.f : 0.f,ContactShadows ? 0.6f : 0.f,0.f,0.f);
		Occlusion.Set("Proj",Proj);
		Occlusion.Set("Light",Light);
		Occlusion.Set("Strength",&Strength.X,2 * sizeof(FLOAT));
		Occlusion.Set("FrameIndex",(FLOAT)(FrameCount & 1023));
		FMetalPostInput Inputs[] = { { "Depth", World.Depth } };
		DrawFullscreen(Occlusion,OcclusionTarget.Texture,OcclusionTarget.Width,OcclusionTarget.Height,Inputs,ARRAY_COUNT(Inputs));
		OcclusionTexture = Accumulate(OcclusionResolve,OcclusionTarget,OcclusionHistory,OcclusionHistoryValid,MPF_RGBA8,Proj,Reproject);
	}
	else
		OcclusionHistoryValid = 0;

	FMetalTexture* IndirectTexture = World.Color;
	if( Bounce )
	{
		// Ten bits would clip bright glows, and the history would leave dim haze stuck a few steps off.
		// A quarter of the world size, the light it bounces changes slowly across the screen.
		CreatePostTarget(IndirectTarget,(World.Width + 3) / 4,(World.Height + 3) / 4,MPF_RG11B10F);
		Indirect.Set("Scale",4.f);
		Indirect.Set("Proj",Proj);
		Indirect.Set("FrameIndex",(FLOAT)(FrameCount & 1023));
		Indirect.Set("Up",&Up.X,sizeof(FVector));
		Indirect.Set("Fog",ViewFog);
		Indirect.Set("FogColor",&RI.ViewFogColor.X,sizeof(FVector));
		FMetalPostInput Inputs[] = { { "Frame", World.Color }, { "Depth", World.Depth } };
		DrawFullscreen(Indirect,IndirectTarget.Texture,IndirectTarget.Width,IndirectTarget.Height,Inputs,ARRAY_COUNT(Inputs));
		IndirectTexture = Accumulate(Resolve,IndirectTarget,IndirectHistory,IndirectHistoryValid,MPF_RG11B10F,Proj,Reproject);
	}
	else
		IndirectHistoryValid = 0;

	if( FogLights )
	{
		static const ANSICHAR* Names[] = { "Sun", "SunColor", "SunU", "SunV", "SunAxis", "Fog" };
		CreatePostTarget(ScatteringTarget,(World.Width + 1) / 2,(World.Height + 1) / 2,MPF_RG11B10F);
		Volumetric.Set("Proj",Proj);
		Volumetric.Set("NumLights",&FogLights->NumLights,sizeof(INT));
		Volumetric.Set("FrameIndex",(FLOAT)(FrameCount & 1023));
		Volumetric.Set("View",&WorldToCamera.M[0][0],sizeof(FMatrix));
		Volumetric.Set("LightPosition",FogLights->Position,sizeof(FogLights->Position));
		Volumetric.Set("LightColor",FogLights->Color,sizeof(FogLights->Color));
		Volumetric.Set("LightSpot",FogLights->Spot,sizeof(FogLights->Spot));
		for( INT i=0; i<ARRAY_COUNT(Names); i++ )
			Volumetric.Set(Names[i],(&FogLights->Sun)[i]);
		FMetalPostInput Inputs[] = { { "Atlas", ShadowAtlas }, { "SunMap", SunShadow }, { "Depth", World.Depth } };
		DrawFullscreen(Volumetric,ScatteringTarget.Texture,ScatteringTarget.Width,ScatteringTarget.Height,Inputs,ARRAY_COUNT(Inputs));
	}
	else
		ScatterHistoryValid = 0;
	FMetalTexture* ScatterTexture = FogLights ? Accumulate(Resolve,ScatteringTarget,ScatterHistory,ScatterHistoryValid,MPF_RG11B10F,Proj,Reproject) : World.Color;
	FrameViewValid = ViewValid;

	// A thin lens in front of a 24 mm high frame at f/1.4, which at this wide view blurs only gently.
	// The circle of confusion is limited to 1% of the height. A unit is 1.905 cm. Focusing closer than
	// twice the focal length would leave no image.
	UBOOL	Defocus = FocusDistance > 0.f;
	FLOAT	FocalLength = 12.f / Proj.Y,
			FocusMM = Max(FocusDistance * 19.05f,FocalLength * 2.f);
	FVector	Focus(Defocus ? Square(FocalLength) / 1.4f / (FocusMM - FocalLength) / 24.f * World.Height : 0.f,FocusDistance,0.01f * World.Height);
	FPlane	Params(1.f / Max(Gamma,0.1f),DepthPasses ? 1.f : 0.f,Bounce ? 1.f : 0.f,Reflections ? 1.f : 0.f);
	DWORD	Seed = FrameCount;
	FPlane	Fog = ViewFog;
	// The time wraps so the waves keep their precision, a jump every quarter hour goes unseen.
	FPlane	Haze(ViewValid && HeatHaze ? 1.f : 0.f,(FLOAT)fmod(appSeconds(),1024.0),0.f,0.f);
	FMetalPostProgram& P = Composite;
	P.Set("Proj",Proj);
	P.Set("Params",Params);
	P.Set("Focus",&Focus.X,sizeof(FVector));
	P.Set("Seed",&Seed,sizeof(Seed));
	P.Set("Volumetric",FogLights ? 1.f : 0.f);
	P.Set("Up",&Up.X,sizeof(FVector));
	P.Set("Fog",Fog);
	P.Set("FogColor",&RI.ViewFogColor.X,sizeof(FVector));
	P.Set("Haze",&Haze.X,2 * sizeof(FLOAT));
	P.Set("Blasts",Blasts,2 * HEAT_BLASTS * sizeof(FPlane));
	P.Set("Reproject",&Reproject.M[0][0],sizeof(FMatrix));
	P.Set("PrevProj",PrevProj);
	P.Set("Motion",0.f);
	// Disabled inputs still get a valid texture, their weight is zero.
	FMetalPostInput Inputs[] =
	{
		{ "Frame", World.Color }, { "Occlusion", OcclusionTexture }, { "Depth", World.Depth },
		{ "Reflection", World.Extra[MET_Reflection] ? World.Extra[MET_Reflection] : World.Color },
		{ "Scattering", ScatterTexture }, { "Indirect", IndirectTexture },
		{ "Albedo", World.Extra[MET_Albedo] ? World.Extra[MET_Albedo] : World.Color },
	};
	// A world smaller than the drawable is finished at its own size and scaled up by MetalFX, otherwise the
	// last pass stretches it into the drawable like OpenGLDrv.
	// The temporal scaler also runs at the drawable's size, then it only antialiases.
	UBOOL			Temporal = TemporalActive,
					Upscale = Temporal || (Upscaling && SupportsUpscaling && (World.Width < DrawableWidth || World.Height < DrawableHeight));
	if( Upscale )
		CreatePostTarget(ScaledTarget,World.Width,World.Height,MPF_BGRA8);
	FMetalTexture*	Final = Upscale ? ScaledTarget.Texture : NULL;
	INT				FinalWidth = Upscale ? World.Width : DrawableWidth,
					FinalHeight = Upscale ? World.Height : DrawableHeight;
	if( Defocus )
	{
		CreatePostTarget(FocusTarget,World.Width,World.Height,MPF_RGBA8);
		DrawFullscreen(P,FocusTarget.Texture,FocusTarget.Width,FocusTarget.Height,Inputs,ARRAY_COUNT(Inputs));
		DepthOfFieldPass.Set("Params",Params);
		DepthOfFieldPass.Set("Focus",&Focus.X,sizeof(FVector));
		DepthOfFieldPass.Set("Seed",&Seed,sizeof(Seed));
		FMetalPostInput Blur[] = { { "Frame", FocusTarget.Texture }, { "Depth", World.Depth } };
		DrawFullscreen(DepthOfFieldPass,Final,FinalWidth,FinalHeight,Blur,ARRAY_COUNT(Blur));
	}
	else
		DrawFullscreen(P,Final,FinalWidth,FinalHeight,Inputs,ARRAY_COUNT(Inputs));
	if( Upscale )
	{
		FMetalTexture* Upscaled = NULL;
		if( Temporal )
		{
			CreatePostTarget(MotionTarget,World.Width,World.Height,MPF_RG16F);
			MotionPass.Set("Proj",Proj);
			MotionPass.Set("Reproject",&Reproject.M[0][0],sizeof(FMatrix));
			MotionPass.Set("PrevProj",PrevProj);
			MotionPass.Set("HasVelocity",World.Velocity && PrevViewValid ? 1.f : 0.f);
			FMetalPostInput Motion[] = { { "Depth", World.Depth }, { "Velocity", World.Velocity ? World.Velocity : World.Color } };
			DrawFullscreen(MotionPass,MotionTarget.Texture,MotionTarget.Width,MotionTarget.Height,Motion,ARRAY_COUNT(Motion));
			// Without a view last frame, as after a cut or a load, the history is of something else.
			Upscaled = MetalUpscaleTemporal(Backend,ScaledTarget.Texture,World.Depth,MotionTarget.Texture,DrawableWidth,DrawableHeight,JitterX,JitterY,!ViewValid || !PrevViewValid);
		}
		else
			Upscaled = MetalUpscale(Backend,ScaledTarget.Texture,DrawableWidth,DrawableHeight);
		FMetalPostInput Copy[] = { { "Frame", Upscaled ? Upscaled : ScaledTarget.Texture } };
		DrawFullscreen(CopyPass,NULL,DrawableWidth,DrawableHeight,Copy,ARRAY_COUNT(Copy));
	}
	if( RI.OverlayUsed )
	{
		FMetalPostInput Overlay[] = { { "Frame", OverlayTarget.Texture } };
		DrawFullscreen(OverlayPass,NULL,DrawableWidth,DrawableHeight,Overlay,ARRAY_COUNT(Overlay),1);
	}
	if( ViewValid )
	{
		PrevWorldToCamera	= WorldToCamera;
		PrevWorldToScreen	= WorldToCamera * CameraToScreen;
		PrevProj			= Proj;
	}

	unguard;
}

FRenderCaps* UMetalRenderDevice::GetRenderCaps()
{
	RenderCaps.PixelShaderVersion			= 14;
	RenderCaps.MaxSimultaneousTerrainLayers	= 4;
	RenderCaps.TerrainSubdivision			= 1;
	RenderCaps.ImprovedFoliage				= 0;
	return &RenderCaps;
}
