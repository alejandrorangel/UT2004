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
}

void UMetalRenderDevice::StaticConstructor()
{
	new(GetClass(),TEXT("UseVSync"),		RF_Public)UBoolProperty(CPP_PROPERTY(UseVSync),			TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("ReduceMouseLag"),	RF_Public)UBoolProperty(CPP_PROPERTY(ReduceMouseLag),	TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("DefaultTexMipBias"),RF_Public)UFloatProperty(CPP_PROPERTY(DefaultTexMipBias),TEXT("Options"),0);
	UseVSync = 0;
	ReduceMouseLag = 1;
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

FRenderCaps* UMetalRenderDevice::GetRenderCaps()
{
	RenderCaps.PixelShaderVersion			= 14;
	RenderCaps.MaxSimultaneousTerrainLayers	= 4;
	RenderCaps.TerrainSubdivision			= 1;
	RenderCaps.ImprovedFoliage				= 0;
	return &RenderCaps;
}
