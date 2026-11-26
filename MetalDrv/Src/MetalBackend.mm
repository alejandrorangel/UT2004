// See MetalBackend.h. Built with ARC, so the Metal objects held here are released with the struct.

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_metal.h>
#include <string.h>

#include "MetalBackend.h"

// The scene is drawn into textures of its own like in OpenGLDrv. Until those exist the frame draws
// straight into the drawable, which has no depth, so a depth texture of the drawable's size goes with it.
struct FMetalBackend
{
	SDL_Window*					Window = nullptr;
	SDL_MetalView				View = nullptr;
	id<MTLDevice>				Device = nil;
	id<MTLCommandQueue>			Queue = nil;
	CAMetalLayer*				Layer = nil;
	dispatch_semaphore_t		FrameSlots = nil;
	int							MaxFramesInFlight = 2;

	id<MTLCommandBuffer>		Commands = nil;
	id<CAMetalDrawable>			Drawable = nil;
	id<MTLTexture>				Depth = nil;
	id<MTLRenderCommandEncoder>	Encoder = nil;
	MTLViewport					Viewport = {};

	// The clear the next pass loads with, see MetalClear.
	bool						ClearColor = false,
								ClearDepth = false;
	MTLClearColor				ClearColorValue = {};
	double						ClearDepthValue = 1.0;
};

FMetalBackend* MetalCreate(SDL_Window* Window,char* Name,int NameSize)
{
	@autoreleasepool
	{
		id<MTLDevice> Device = MTLCreateSystemDefaultDevice();
		if( !Device )
			return nullptr;
		SDL_MetalView View = SDL_Metal_CreateView(Window);
		if( !View )
			return nullptr;

		FMetalBackend* B = new FMetalBackend;
		B->Window	= Window;
		B->View		= View;
		B->Device	= Device;
		B->Queue	= [Device newCommandQueue];
		B->Layer	= (__bridge CAMetalLayer*)SDL_Metal_GetLayer(View);
		B->Layer.device				= Device;
		B->Layer.pixelFormat		= MTLPixelFormatBGRA8Unorm;
		B->Layer.framebufferOnly	= YES;
		B->FrameSlots = dispatch_semaphore_create(B->MaxFramesInFlight);
		if( Name && NameSize > 0 )
		{
			strncpy(Name,Device.name.UTF8String,NameSize - 1);
			Name[NameSize - 1] = 0;
		}
		return B;
	}
}

void MetalDestroy(FMetalBackend* B)
{
	if( !B )
		return;
	MetalWaitIdle(B);
	SDL_Metal_DestroyView(B->View);
	delete B;
}

void MetalSetPresentMode(FMetalBackend* B,bool VSync,bool LowLatency)
{
	B->Layer.displaySyncEnabled = VSync;
	int Wanted = LowLatency ? 1 : 2;
	if( Wanted == B->MaxFramesInFlight )
		return;
	// A semaphore's count can't be lowered while frames hold it, so the old one is drained first.
	MetalWaitIdle(B);
	B->MaxFramesInFlight	= Wanted;
	B->FrameSlots			= dispatch_semaphore_create(Wanted);
}

bool MetalBeginFrame(FMetalBackend* B,int* Width,int* Height)
{
	int W = 0, H = 0;
	SDL_GetWindowSizeInPixels(B->Window,&W,&H);
	if( W <= 0 || H <= 0 )
		return false;
	CGSize Size = CGSizeMake(W,H);
	if( !CGSizeEqualToSize(B->Layer.drawableSize,Size) )
		B->Layer.drawableSize = Size;

	dispatch_semaphore_wait(B->FrameSlots,DISPATCH_TIME_FOREVER);
	@autoreleasepool
	{
		B->Drawable = [B->Layer nextDrawable];
	}
	if( !B->Drawable )
	{
		dispatch_semaphore_signal(B->FrameSlots);
		return false;
	}
	if( !B->Depth || B->Depth.width != (NSUInteger)W || B->Depth.height != (NSUInteger)H )
	{
		MTLTextureDescriptor* Desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:W height:H mipmapped:NO];
		Desc.usage			= MTLTextureUsageRenderTarget;
		Desc.storageMode	= MTLStorageModePrivate;
		B->Depth = [B->Device newTextureWithDescriptor:Desc];
	}

	B->Commands = [B->Queue commandBuffer];
	dispatch_semaphore_t Slots = B->FrameSlots;
	[B->Commands addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(Slots); }];
	B->Viewport = { 0.0, 0.0, (double)W, (double)H, 0.0, 1.0 };
	// The engine clears at the start of most frames, a frame that doesn't starts from black.
	B->ClearColor = B->ClearDepth = true;
	B->ClearColorValue = MTLClearColorMake(0,0,0,1);
	B->ClearDepthValue = 1.0;
	*Width = W;
	*Height = H;
	return true;
}

// Opens a pass into the drawable, loading with the clear MetalClear left or keeping what is there.
static void BeginPass(FMetalBackend* B)
{
	if( B->Encoder )
		return;
	MTLRenderPassDescriptor* Pass = [MTLRenderPassDescriptor renderPassDescriptor];
	Pass.colorAttachments[0].texture		= B->Drawable.texture;
	Pass.colorAttachments[0].loadAction		= B->ClearColor ? MTLLoadActionClear : MTLLoadActionLoad;
	Pass.colorAttachments[0].clearColor		= B->ClearColorValue;
	Pass.colorAttachments[0].storeAction	= MTLStoreActionStore;
	Pass.depthAttachment.texture			= B->Depth;
	Pass.depthAttachment.loadAction			= B->ClearDepth ? MTLLoadActionClear : MTLLoadActionLoad;
	Pass.depthAttachment.clearDepth			= B->ClearDepthValue;
	// Depth is not needed past the frame.
	Pass.depthAttachment.storeAction		= MTLStoreActionDontCare;
	Pass.stencilAttachment.texture			= B->Depth;
	Pass.stencilAttachment.loadAction		= MTLLoadActionClear;
	Pass.stencilAttachment.storeAction		= MTLStoreActionDontCare;
	B->Encoder = [B->Commands renderCommandEncoderWithDescriptor:Pass];
	[B->Encoder setViewport:B->Viewport];
	B->ClearColor = B->ClearDepth = false;
}

void MetalClear(FMetalBackend* B,bool Color,float R,float G,float Bl,float A,bool Depth,float DepthValue)
{
	if( !B->Commands )
		return;
	if( B->Encoder )
	{
		// TODO: a clear within a pass, like the HUD's after the world, needs a quad over the viewport
		// with the clear's colour and depth. Until the pipelines exist the pass is ended and a new one loads with it.
		[B->Encoder endEncoding];
		B->Encoder = nil;
	}
	if( Color )
	{
		B->ClearColor		= true;
		B->ClearColorValue	= MTLClearColorMake(R,G,Bl,A);
	}
	if( Depth )
	{
		B->ClearDepth		= true;
		B->ClearDepthValue	= DepthValue;
	}
}

void MetalSetViewport(FMetalBackend* B,int X,int Y,int Width,int Height)
{
	// Metal's viewport origin is the top left like the engine's, unlike GL's.
	B->Viewport = { (double)X, (double)Y, (double)Width, (double)Height, 0.0, 1.0 };
	if( B->Encoder )
		[B->Encoder setViewport:B->Viewport];
}

void MetalEndFrame(FMetalBackend* B)
{
	if( !B->Commands )
		return;
	// A frame that only cleared still has to load the clear.
	BeginPass(B);
	[B->Encoder endEncoding];
	B->Encoder = nil;
	[B->Commands presentDrawable:B->Drawable];
	[B->Commands commit];
	B->Commands = nil;
	B->Drawable = nil;
}

void MetalWaitIdle(FMetalBackend* B)
{
	// Taking every slot means no frame is in flight.
	for( int i=0; i<B->MaxFramesInFlight; i++ )
		dispatch_semaphore_wait(B->FrameSlots,DISPATCH_TIME_FOREVER);
	for( int i=0; i<B->MaxFramesInFlight; i++ )
		dispatch_semaphore_signal(B->FrameSlots);
}
