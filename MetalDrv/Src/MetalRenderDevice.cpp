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
}

void UMetalRenderDevice::StaticConstructor()
{
	new(GetClass(),TEXT("UseVSync"),		RF_Public)UBoolProperty(CPP_PROPERTY(UseVSync),			TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("ReduceMouseLag"),	RF_Public)UBoolProperty(CPP_PROPERTY(ReduceMouseLag),	TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("Antialiasing"),	RF_Public)UBoolProperty(CPP_PROPERTY(Antialiasing),		TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("ResolutionScale"),	RF_Public)UIntProperty(CPP_PROPERTY(ResolutionScale),	TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("DefaultTexMipBias"),RF_Public)UFloatProperty(CPP_PROPERTY(DefaultTexMipBias),TEXT("Options"),0);
	// This runs on the default object before the config loads, so inis without the keys get these.
	UseVSync = 0;
	ReduceMouseLag = 1;
	Antialiasing = 1;
	ResolutionScale = 100;
	// The heat haze is a post process, which this device does not have yet.
	HeatHaze = 0;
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
		Backend = MetalCreate((SDL_Window*)Viewport->GetWindow(),Name,sizeof(Name));
		if( !Backend )
		{
			debugf(NAME_Warning,TEXT("MetalDrv: No Metal view on the window: %s"),appFromAnsi(SDL_GetError()));
			return 0;
		}
		GpuName		= appFromAnsi(Name);
		SupportsBC	= MetalSupportsBC(Backend);
		debugf(TEXT("MetalDrv: %s, BC textures %i"),*GpuName,SupportsBC);
		// Beside OpenGLDrv's, in the folder the game writes to: the home folder's or, with -nohomedir, the install's.
		FString Base = GFileManager->CalcHomeDir();
		if( Base.Right(1) != PATH_SEPARATOR )
			Base += PATH_SEPARATOR;
		ShaderCacheDirectory = Base + TEXT("..") PATH_SEPARATOR TEXT("ShaderCache") PATH_SEPARATOR TEXT("Metal");
		MetalSetCacheDirectory(Backend,appToAnsi(*ShaderCacheDirectory));
		StartPostProgram(Composite,GLSLCompositeFragmentShader);
	}
	MetalSetPresentMode(Backend,UseVSync != 0,ReduceMouseLag != 0);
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
		if( Composite.Program )
			MetalReleaseProgram(Composite.Program);
		Composite.Program = NULL;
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
	return 0;
}

FRenderInterface* UMetalRenderDevice::Lock(UViewport* Viewport,BYTE* HitData,INT* HitSize)
{
	guard(UMetalRenderDevice::Lock);

	INT Width = 0, Height = 0;
	FrameBegun = Backend && MetalBeginFrame(Backend,&Width,&Height);
	if( FrameBegun )
	{
		DrawableWidth	= Width;
		DrawableHeight	= Height;
		FrameCount++;
		// Window resizes and the menu's settings reach the device without SetRes.
		INT Scale = Clamp(ResolutionScale,50,100);
		CreateWorld((Width * Scale + 99) / 100,(Height * Scale + 99) / 100,Antialiasing ? 4 : 0);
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

void UMetalRenderDevice::ReadPixels(UViewport* Viewport,FColor* Pixels,UBOOL Flipped)
{
	guard(UMetalRenderDevice::ReadPixels);
	// TODO: the drawable is framebufferOnly, screenshots will read the scene texture once there is one.
	if( Viewport && Pixels )
		appMemzero(Pixels,Viewport->SizeX * Viewport->SizeY * sizeof(FColor));
	unguard;
}

void UMetalRenderDevice::CreateWorld(INT Width,INT Height,INT Samples)
{
	if( World.Color && World.Width == Width && World.Height == Height && World.Samples == Samples )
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
}

void UMetalRenderDevice::DestroyWorld()
{
	FMetalTexture* Textures[] = { World.Color, World.Depth, World.MultisampleColor, World.MultisampleDepth };
	for( INT i=0; i<ARRAY_COUNT(Textures); i++ )
		if( Textures[i] )
			MetalReleaseTexture(Textures[i]);
	appMemzero(&World,sizeof(World));
}

// As OpenGLDrv's PostProcess with every effect off: the composite reads the world, scales it to the
// drawable and applies the gamma, so it works without OS gamma ramps and leaves the HUD and menus alone.
void UMetalRenderDevice::PostProcess(FLOAT Gamma)
{
	guard(UMetalRenderDevice::PostProcess);

	FMetalPostProgram& P = Composite;
	if( !P.Program || MetalProgramReady(P.Program,1) != 1 )
		return;
	FMetalRenderInterface&	RI = RenderInterface;
	const FMatrix&			CameraToScreen = RI.ViewCameraToScreen;
	FPlane	Proj(CameraToScreen.M[0][0] ? 1.f / CameraToScreen.M[0][0] : 1.f,CameraToScreen.M[1][1] ? 1.f / CameraToScreen.M[1][1] : 1.f,CameraToScreen.M[2][2],CameraToScreen.M[3][2]);
	FVector	Up = RI.ViewWorldToCamera.TransformNormal(FVector(0,0,1)).SafeNormal();
	FPlane	Params(1.f / Max(Gamma,0.1f),0.f,0.f,0.f);
	FVector	Focus(0.f,0.f,0.01f * World.Height);
	DWORD	Seed = FrameCount;
	FPlane	Fog = RI.ViewFog;
	Fog.W = 0.f;
	FPlane	Haze(0.f,(FLOAT)fmod(appSeconds(),1024.0),0.f,0.f);
	FPlane	Blasts[2 * HEAT_BLASTS];
	appMemzero(Blasts,sizeof(Blasts));
	P.Set("Proj",Proj);
	P.Set("Params",Params);
	P.Set("Focus",&Focus.X,sizeof(FVector));
	P.Set("Seed",&Seed,sizeof(Seed));
	P.Set("Volumetric",0.f);
	P.Set("Up",&Up.X,sizeof(FVector));
	P.Set("Fog",Fog);
	P.Set("FogColor",&RI.ViewFogColor.X,sizeof(FVector));
	P.Set("Haze",&Haze.X,2 * sizeof(FLOAT));
	P.Set("Blasts",Blasts,sizeof(Blasts));
	P.Set("Reproject",&FMatrix::Identity.M[0][0],sizeof(FMatrix));
	P.Set("PrevProj",Proj);
	P.Set("Motion",0.f);

	static FMetalDraw D;
	appMemzero(&D,sizeof(D));
	D.Program		= P.Program;
	D.Primitive		= MP_Triangles;
	D.Count			= 3;
	D.Uniforms		= P.Uniforms.Num() ? &P.Uniforms(0) : NULL;
	D.UniformSize	= P.Uniforms.Num();
	// Disabled inputs still get a valid texture, their weight is zero.
	static const ANSICHAR* Inputs[] = { "Frame", "Occlusion", "Reflection", "Scattering", "Indirect", "Albedo", "Depth" };
	for( INT i=0; i<ARRAY_COUNT(Inputs); i++ )
	{
		INT Slot = P.Slot(Inputs[i]);
		if( Slot == INDEX_NONE )
			continue;
		UBOOL IsDepth = i == ARRAY_COUNT(Inputs) - 1;
		D.Textures[Slot]		= IsDepth ? World.Depth : World.Color;
		D.SamplerFlags[Slot]	= GSF_ClampU | GSF_ClampV | (IsDepth ? GSF_Nearest : 0);
		D.NumTextures			= Max(D.NumTextures,Slot + 1);
	}
	D.Viewport[2]	= DrawableWidth;
	D.Viewport[3]	= DrawableHeight;
	D.DepthFar		= 1.f;
	MetalSetTarget(Backend,NULL);
	MetalDraw(Backend,&D);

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
