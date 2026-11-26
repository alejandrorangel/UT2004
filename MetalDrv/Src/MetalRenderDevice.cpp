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
}

void UMetalRenderDevice::StaticConstructor()
{
	new(GetClass(),TEXT("UseVSync"),		RF_Public)UBoolProperty(CPP_PROPERTY(UseVSync),			TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("ReduceMouseLag"),	RF_Public)UBoolProperty(CPP_PROPERTY(ReduceMouseLag),	TEXT("Options"),CPF_Config);
	new(GetClass(),TEXT("DefaultTexMipBias"),RF_Public)UFloatProperty(CPP_PROPERTY(DefaultTexMipBias),TEXT("Options"),0);
	UseVSync = 1;
}

UBOOL UMetalRenderDevice::Init()
{
	guard(UMetalRenderDevice::Init);

	// The shaders will give the engine D3D conventions, like OpenGLDrv's.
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
		GpuName = appFromAnsi(Name);
		debugf(NAME_Init,TEXT("MetalDrv: %s"),*GpuName);
	}
	MetalSetPresentMode(Backend,UseVSync != 0,ReduceMouseLag != 0);
	return 1;

	unguard;
}

void UMetalRenderDevice::Exit(UViewport* Viewport)
{
	guard(UMetalRenderDevice::Exit);
	if( Backend )
	{
		Flush(Viewport);
		MetalDestroy(Backend);
		Backend = NULL;
	}
	unguard;
}

void UMetalRenderDevice::Flush(UViewport* Viewport)
{
	guard(UMetalRenderDevice::Flush);
	// Nothing is cached yet. Once resources are, the GPU must be done with them before they go.
	if( Backend )
		MetalWaitIdle(Backend);
	PrecacheOnFlip = 1;
	unguard;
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
	LockedViewport = Viewport;
	RenderInterface.Locked(Viewport);
	return &RenderInterface;

	unguard;
}

void UMetalRenderDevice::Unlock(FRenderInterface* RI)
{
	RenderInterface.Unlocked();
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
	// The same as OpenGLDrv once the materials draw, until then the engine takes the simplest paths.
	RenderCaps.PixelShaderVersion			= 14;
	RenderCaps.MaxSimultaneousTerrainLayers	= 4;
	RenderCaps.TerrainSubdivision			= 1;
	RenderCaps.ImprovedFoliage				= 0;
	return &RenderCaps;
}
