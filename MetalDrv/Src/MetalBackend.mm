// See MetalBackend.h. Built with ARC, so the Metal objects held here are released with their owners.

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_metal.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <vector>

#include "MetalBackend.h"

struct FMetalBuffer
{
	id<MTLBuffer>	Buffer;
};

struct FMetalTexture
{
	id<MTLTexture>	Texture;
	int				Format;
};

struct FMetalProgram
{
	id<MTLFunction>	Vertex,
					Fragment;
	unsigned		Attributes;		// Bit per attribute the vertex function reads.
};

// Memory for one frame's data, reused once the GPU is past that frame.
struct FMetalRing
{
	std::vector<id<MTLBuffer>>	Buffers;
	size_t						Current = 0;
	int							Used = 0;
};

enum
{
	RING_COUNT			= 3,	// More than the frames in flight, so the one refilled is never read.
	RING_CHUNK			= 4 << 20,
	DEFAULTS_BUFFER		= METAL_FIRST_VERTEX_BUFFER + METAL_MAX_STREAMS,
	SAMPLER_VARIANTS	= 32,
};

// The scene is drawn into textures of its own like in OpenGLDrv. Until those exist the frame draws
// straight into the drawable, with a depth texture of the drawable's size.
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
	int							Width = 0,
								Height = 0;

	// The clear the next pass loads with, see MetalClear.
	bool						ClearColor = false,
								ClearDepth = false;
	MTLClearColor				ClearColorValue = {};
	double						ClearDepthValue = 1.0;

	FMetalRing					Rings[RING_COUNT];
	unsigned					Frame = 0;

	std::unordered_map<std::string,id<MTLRenderPipelineState>>	Pipelines;
	id<MTLDepthStencilState>	DepthStates[4];
	id<MTLSamplerState>			Samplers[SAMPLER_VARIANTS];
	id<MTLTexture>				Black = nil;	// What an empty texture slot samples, like an incomplete GL texture.
	id<MTLRenderPipelineState>	ClearPipelines[2];	// Without and with colour writes.
};

// A triangle over the viewport, whose depth range is the clear's depth.
static const char* ClearShaders =
	"#include <metal_stdlib>\n"
	"using namespace metal;\n"
	"vertex float4 ClearVertex(uint I [[vertex_id]])\n"
	"{\n"
	"	float2 C = float2((I << 1) & 2, I & 2);\n"
	"	return float4(C * 2.0 - 1.0, 0.0, 1.0);\n"
	"}\n"
	"fragment float4 ClearFragment(constant float4& Color [[buffer(0)]])\n"
	"{\n"
	"	return Color;\n"
	"}\n";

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

		for( int i=0; i<4; i++ )
		{
			MTLDepthStencilDescriptor* Desc = [MTLDepthStencilDescriptor new];
			Desc.depthCompareFunction	= (i & 1) ? MTLCompareFunctionLessEqual : MTLCompareFunctionAlways;
			Desc.depthWriteEnabled		= (i & 2) != 0;
			B->DepthStates[i] = [Device newDepthStencilStateWithDescriptor:Desc];
		}
		MTLTextureDescriptor* BlackDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:1 height:1 mipmapped:NO];
		B->Black = [Device newTextureWithDescriptor:BlackDesc];
		const unsigned char Pixel[4] = { 0, 0, 0, 255 };
		[B->Black replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0 withBytes:Pixel bytesPerRow:4];

		NSError* Failure = nil;
		id<MTLLibrary> Clear = [Device newLibraryWithSource:[NSString stringWithUTF8String:ClearShaders] options:nil error:&Failure];
		for( int i=0; Clear && i<2; i++ )
		{
			MTLRenderPipelineDescriptor* Desc = [MTLRenderPipelineDescriptor new];
			Desc.vertexFunction		= [Clear newFunctionWithName:@"ClearVertex"];
			Desc.fragmentFunction	= [Clear newFunctionWithName:@"ClearFragment"];
			Desc.colorAttachments[0].pixelFormat		= MTLPixelFormatBGRA8Unorm;
			Desc.colorAttachments[0].writeMask			= i ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
			Desc.depthAttachmentPixelFormat				= MTLPixelFormatDepth32Float_Stencil8;
			Desc.stencilAttachmentPixelFormat			= MTLPixelFormatDepth32Float_Stencil8;
			B->ClearPipelines[i] = [Device newRenderPipelineStateWithDescriptor:Desc error:&Failure];
		}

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

bool MetalSupportsBC(FMetalBackend* B)
{
	return B->Device.supportsBCTextureCompression;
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
	B->Width = W;
	B->Height = H;

	// The frame slot is free, so the ring that frame used is too.
	FMetalRing& Ring = B->Rings[++B->Frame % RING_COUNT];
	Ring.Current	= 0;
	Ring.Used		= 0;

	B->Commands = [B->Queue commandBuffer];
	dispatch_semaphore_t Slots = B->FrameSlots;
	[B->Commands addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(Slots); }];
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
	// Kept across the passes a clear between draws splits the frame into, dropped at its end.
	Pass.depthAttachment.storeAction		= MTLStoreActionStore;
	Pass.stencilAttachment.texture			= B->Depth;
	Pass.stencilAttachment.loadAction		= MTLLoadActionClear;
	Pass.stencilAttachment.storeAction		= MTLStoreActionDontCare;
	B->Encoder = [B->Commands renderCommandEncoderWithDescriptor:Pass];
	[B->Encoder setFrontFacingWinding:MTLWindingCounterClockwise];
	B->ClearColor = B->ClearDepth = false;
}

void MetalClear(FMetalBackend* B,bool Color,float R,float G,float Bl,float A,bool Depth,float DepthValue,const int* Rect)
{
	if( !B->Commands || (!Color && !Depth) )
		return;
	bool Whole = Rect[0] <= 0 && Rect[1] <= 0 && Rect[0] + Rect[2] >= B->Width && Rect[1] + Rect[3] >= B->Height;
	if( Whole && !B->Encoder )
	{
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
		return;
	}
	int X0 = Rect[0] < 0 ? 0 : Rect[0], Y0 = Rect[1] < 0 ? 0 : Rect[1];
	int X1 = Rect[0] + Rect[2] > B->Width ? B->Width : Rect[0] + Rect[2], Y1 = Rect[1] + Rect[3] > B->Height ? B->Height : Rect[1] + Rect[3];
	if( X1 <= X0 || Y1 <= Y0 || !B->ClearPipelines[Color ? 1 : 0] )
		return;
	BeginPass(B);
	id<MTLRenderCommandEncoder> E = B->Encoder;
	[E setRenderPipelineState:B->ClearPipelines[Color ? 1 : 0]];
	[E setDepthStencilState:B->DepthStates[Depth ? 2 : 0]];
	[E setCullMode:MTLCullModeNone];
	[E setDepthBias:0.f slopeScale:0.f clamp:0.f];
	[E setViewport:(MTLViewport){ (double)X0, (double)Y0, (double)(X1 - X0), (double)(Y1 - Y0), DepthValue, DepthValue }];
	[E setScissorRect:(MTLScissorRect){ (NSUInteger)X0, (NSUInteger)Y0, (NSUInteger)(X1 - X0), (NSUInteger)(Y1 - Y0) }];
	float Value[4] = { R, G, Bl, A };
	[E setFragmentBytes:Value length:sizeof(Value) atIndex:0];
	[E drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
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

FMetalBuffer* MetalCreateBuffer(FMetalBackend* B,int Size)
{
	FMetalBuffer* Buffer = new FMetalBuffer;
	Buffer->Buffer = [B->Device newBufferWithLength:(Size > 0 ? Size : 4) options:MTLResourceStorageModeShared];
	return Buffer;
}

void* MetalBufferContents(FMetalBuffer* Buffer)
{
	return Buffer->Buffer.contents;
}

// The command buffers keep what they use alive, so a buffer may go while the GPU reads it.
void MetalReleaseBuffer(FMetalBuffer* Buffer)
{
	delete Buffer;
}

void* MetalTransient(FMetalBackend* B,int Size,int Alignment,FMetalBuffer** Buffer,int* Offset)
{
	// The handles stay valid for the frame, the buffers they name live in the ring.
	static thread_local FMetalBuffer Handles[RING_COUNT][256];
	FMetalRing& Ring = B->Rings[B->Frame % RING_COUNT];
	int At = (Ring.Used + Alignment - 1) / Alignment * Alignment;
	while( Ring.Current < Ring.Buffers.size() && At + Size > (int)Ring.Buffers[Ring.Current].length )
	{
		Ring.Current++;
		At = 0;
	}
	if( Ring.Current == Ring.Buffers.size() )
	{
		Ring.Buffers.push_back([B->Device newBufferWithLength:(Size > RING_CHUNK ? Size : RING_CHUNK) options:MTLResourceStorageModeShared]);
		At = 0;
	}
	Ring.Used = At + Size;
	FMetalBuffer* Handle = &Handles[B->Frame % RING_COUNT][Ring.Current % 256];
	Handle->Buffer = Ring.Buffers[Ring.Current];
	*Buffer = Handle;
	*Offset = At;
	return (unsigned char*)Handle->Buffer.contents + At;
}

static MTLPixelFormat PixelFormat(int Format)
{
	switch( Format )
	{
	case MPF_BC1:	return MTLPixelFormatBC1_RGBA;
	case MPF_BC2:	return MTLPixelFormatBC2_RGBA;
	case MPF_BC3:	return MTLPixelFormatBC3_RGBA;
	default:		return MTLPixelFormatBGRA8Unorm;
	}
}

FMetalTexture* MetalCreateTexture(FMetalBackend* B,bool Cube,EMetalPixelFormat Format,int Width,int Height,int NumMips)
{
	MTLTextureDescriptor* Desc = Cube
		? [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:PixelFormat(Format) size:Width mipmapped:NO]
		: [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:PixelFormat(Format) width:Width height:Height mipmapped:NO];
	Desc.mipmapLevelCount	= NumMips;
	Desc.usage				= MTLTextureUsageShaderRead;
	Desc.storageMode		= MTLStorageModeShared;
	FMetalTexture* Texture = new FMetalTexture;
	Texture->Texture	= [B->Device newTextureWithDescriptor:Desc];
	Texture->Format		= Format;
	return Texture;
}

void MetalUploadTexture(FMetalTexture* Texture,int Face,int Mip,int X,int Y,int Width,int Height,const void* Data,int Pitch)
{
	int Rows = Texture->Format == MPF_BGRA8 ? Height : (Height + 3) / 4;
	[Texture->Texture replaceRegion:MTLRegionMake2D(X,Y,Width,Height) mipmapLevel:Mip slice:Face withBytes:Data bytesPerRow:Pitch bytesPerImage:(NSUInteger)Pitch * Rows];
}

void MetalReleaseTexture(FMetalTexture* Texture)
{
	delete Texture;
}

FMetalProgram* MetalCreateProgram(FMetalBackend* B,const char* VertexMSL,const char* FragmentMSL,char* Error,int ErrorSize)
{
	@autoreleasepool
	{
		const char*		Sources[2] = { VertexMSL, FragmentMSL };
		id<MTLFunction>	Functions[2];
		MTLCompileOptions* Options = [MTLCompileOptions new];
		Options.mathMode = MTLMathModeSafe;
		for( int i=0; i<2; i++ )
		{
			NSError* Failure = nil;
			id<MTLLibrary> Library = [B->Device newLibraryWithSource:[NSString stringWithUTF8String:Sources[i]] options:Options error:&Failure];
			Functions[i] = Library ? [Library newFunctionWithName:@"main0"] : nil;
			if( !Functions[i] )
			{
				snprintf(Error,ErrorSize,"%s shader: %s",i ? "Fragment" : "Vertex",Failure ? Failure.localizedDescription.UTF8String : "no main0");
				return nullptr;
			}
		}
		FMetalProgram* Program = new FMetalProgram;
		Program->Vertex		= Functions[0];
		Program->Fragment	= Functions[1];
		Program->Attributes	= 0;
		for( MTLVertexAttribute* Attribute in Functions[0].vertexAttributes )
			if( Attribute.active && Attribute.attributeIndex < METAL_MAX_ATTRIBUTES )
				Program->Attributes |= 1u << Attribute.attributeIndex;
		return Program;
	}
}

void MetalReleaseProgram(FMetalProgram* Program)
{
	delete Program;
}

static MTLVertexFormat VertexFormat(int Format)
{
	switch( Format )
	{
	case MVF_Float1:	return MTLVertexFormatFloat;
	case MVF_Float2:	return MTLVertexFormatFloat2;
	case MVF_Float3:	return MTLVertexFormatFloat3;
	case MVF_Color:		return MTLVertexFormatUChar4Normalized;
	default:			return MTLVertexFormatFloat4;
	}
}

static const MTLBlendFactor BlendFactors[] =
{
	MTLBlendFactorZero, MTLBlendFactorOne, MTLBlendFactorSourceColor, MTLBlendFactorOneMinusSourceColor,
	MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha, MTLBlendFactorDestinationColor,
};

// What a pipeline state depends on, as bytes for the cache.
struct FPipelineKey
{
	FMetalProgram*			Program;
	FMetalVertexAttribute	Attributes[METAL_MAX_ATTRIBUTES];
	int						Strides[METAL_MAX_STREAMS];
	unsigned short			PerInstance;
	bool					Blend;
	unsigned char			SrcBlend,
							DstBlend;
};

static id<MTLRenderPipelineState> Pipeline(FMetalBackend* B,const FMetalDraw* D)
{
	FPipelineKey Key;
	memset(&Key,0,sizeof(Key));
	Key.Program = D->Program;
	for( int i=0; i<METAL_MAX_ATTRIBUTES; i++ )
		if( D->Program->Attributes & (1u << i) )
			Key.Attributes[i] = D->Attributes[i];
	for( int i=0; i<D->NumStreams; i++ )
	{
		Key.Strides[i] = D->Streams[i].Stride;
		if( D->Streams[i].PerInstance )
			Key.PerInstance |= 1 << i;
	}
	Key.Blend		= D->Blend;
	Key.SrcBlend	= D->Blend ? D->SrcBlend : 0;
	Key.DstBlend	= D->Blend ? D->DstBlend : 0;
	std::string Bytes((const char*)&Key,sizeof(Key));
	auto Found = B->Pipelines.find(Bytes);
	if( Found != B->Pipelines.end() )
		return Found->second;

	@autoreleasepool
	{
		MTLRenderPipelineDescriptor* Desc = [MTLRenderPipelineDescriptor new];
		Desc.vertexFunction		= D->Program->Vertex;
		Desc.fragmentFunction	= D->Program->Fragment;
		MTLVertexDescriptor* Vertex = [MTLVertexDescriptor vertexDescriptor];
		bool UsesDefaults = false;
		for( int i=0; i<METAL_MAX_ATTRIBUTES; i++ )
		{
			if( !(D->Program->Attributes & (1u << i)) )
				continue;
			const FMetalVertexAttribute& A = Key.Attributes[i];
			if( A.Format == MVF_None || A.Stream >= D->NumStreams )
			{
				Vertex.attributes[i].format			= MTLVertexFormatFloat4;
				Vertex.attributes[i].offset			= i * 16;
				Vertex.attributes[i].bufferIndex	= DEFAULTS_BUFFER;
				UsesDefaults = true;
			}
			else
			{
				Vertex.attributes[i].format			= VertexFormat(A.Format);
				Vertex.attributes[i].offset			= A.Offset;
				Vertex.attributes[i].bufferIndex	= METAL_FIRST_VERTEX_BUFFER + A.Stream;
			}
		}
		for( int i=0; i<D->NumStreams; i++ )
		{
			MTLVertexBufferLayoutDescriptor* Layout = Vertex.layouts[METAL_FIRST_VERTEX_BUFFER + i];
			Layout.stride		= Key.Strides[i] > 0 ? Key.Strides[i] : 4;
			Layout.stepFunction	= (Key.PerInstance & (1 << i)) ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
		}
		if( UsesDefaults )
		{
			// One value for every vertex, like a disabled GL attribute array.
			MTLVertexBufferLayoutDescriptor* Layout = Vertex.layouts[DEFAULTS_BUFFER];
			Layout.stride		= sizeof(D->Defaults);
			Layout.stepFunction	= MTLVertexStepFunctionConstant;
			Layout.stepRate		= 0;
		}
		Desc.vertexDescriptor = Vertex;
		MTLRenderPipelineColorAttachmentDescriptor* Color = Desc.colorAttachments[0];
		Color.pixelFormat = MTLPixelFormatBGRA8Unorm;
		if( Key.Blend )
		{
			Color.blendingEnabled				= YES;
			Color.sourceRGBBlendFactor			= Color.sourceAlphaBlendFactor		= BlendFactors[Key.SrcBlend];
			Color.destinationRGBBlendFactor		= Color.destinationAlphaBlendFactor	= BlendFactors[Key.DstBlend];
		}
		Desc.depthAttachmentPixelFormat		= MTLPixelFormatDepth32Float_Stencil8;
		Desc.stencilAttachmentPixelFormat	= MTLPixelFormatDepth32Float_Stencil8;
		NSError* Failure = nil;
		id<MTLRenderPipelineState> State = [B->Device newRenderPipelineStateWithDescriptor:Desc error:&Failure];
		if( !State )
			NSLog(@"MetalDrv: pipeline failed: %@",Failure.localizedDescription);
		B->Pipelines[Bytes] = State;
		return State;
	}
}

static id<MTLSamplerState> Sampler(FMetalBackend* B,unsigned Flags)
{
	Flags &= SAMPLER_VARIANTS - 1;
	if( B->Samplers[Flags] )
		return B->Samplers[Flags];
	// EGLSLSamplerFlags: 1 clamp U, 2 clamp V, 4 mipmapped, 8 nearest, 16 isotropic.
	bool Nearest = (Flags & 8) != 0;
	MTLSamplerDescriptor* Desc = [MTLSamplerDescriptor new];
	Desc.sAddressMode	= (Flags & 1) ? MTLSamplerAddressModeClampToEdge : MTLSamplerAddressModeRepeat;
	Desc.tAddressMode	= (Flags & 2) ? MTLSamplerAddressModeClampToEdge : MTLSamplerAddressModeRepeat;
	Desc.rAddressMode	= Desc.tAddressMode;
	Desc.minFilter		= Desc.magFilter = Nearest ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
	Desc.mipFilter		= (Flags & 4) ? (Nearest ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterLinear) : MTLSamplerMipFilterNotMipmapped;
	Desc.maxAnisotropy	= (Flags & (8 | 16)) || !(Flags & 4) ? 1 : 16;
	B->Samplers[Flags] = [B->Device newSamplerStateWithDescriptor:Desc];
	return B->Samplers[Flags];
}

void MetalDraw(FMetalBackend* B,const FMetalDraw* D)
{
	if( !B->Commands || !D->Program || D->Count <= 0 )
		return;
	id<MTLRenderPipelineState> State = Pipeline(B,D);
	if( !State )
		return;
	BeginPass(B);
	id<MTLRenderCommandEncoder> E = B->Encoder;
	[E setRenderPipelineState:State];
	[E setDepthStencilState:B->DepthStates[(D->DepthTest ? 1 : 0) | (D->DepthWrite ? 2 : 0)]];
	[E setCullMode:D->Cull == MC_Front ? MTLCullModeFront : D->Cull == MC_Back ? MTLCullModeBack : MTLCullModeNone];
	[E setDepthBias:D->DepthBias slopeScale:D->DepthSlope clamp:0.f];

	MTLViewport Viewport = { (double)D->Viewport[0], (double)D->Viewport[1], (double)D->Viewport[2], (double)D->Viewport[3], D->DepthNear, D->DepthFar };
	[E setViewport:Viewport];
	// The scissor stays within the drawable, the viewport may not.
	int X0 = D->Viewport[0] < 0 ? 0 : D->Viewport[0], Y0 = D->Viewport[1] < 0 ? 0 : D->Viewport[1];
	int X1 = D->Viewport[0] + D->Viewport[2], Y1 = D->Viewport[1] + D->Viewport[3];
	X1 = X1 > B->Width ? B->Width : X1;
	Y1 = Y1 > B->Height ? B->Height : Y1;
	if( X1 <= X0 || Y1 <= Y0 )
		return;
	[E setScissorRect:(MTLScissorRect){ (NSUInteger)X0, (NSUInteger)Y0, (NSUInteger)(X1 - X0), (NSUInteger)(Y1 - Y0) }];

	for( int i=0; i<D->NumStreams; i++ )
		[E setVertexBuffer:D->Streams[i].Buffer->Buffer offset:D->Streams[i].Offset atIndex:METAL_FIRST_VERTEX_BUFFER + i];
	[E setVertexBytes:D->Defaults length:sizeof(D->Defaults) atIndex:DEFAULTS_BUFFER];
	if( D->UniformSize > 0 )
	{
		[E setVertexBytes:D->Uniforms length:D->UniformSize atIndex:METAL_UNIFORM_BUFFER];
		[E setFragmentBytes:D->Uniforms length:D->UniformSize atIndex:METAL_UNIFORM_BUFFER];
	}
	if( D->SceneSize > 0 )
	{
		[E setVertexBytes:D->Scene length:D->SceneSize atIndex:METAL_SCENE_BUFFER];
		[E setFragmentBytes:D->Scene length:D->SceneSize atIndex:METAL_SCENE_BUFFER];
	}
	for( int i=0; i<D->NumTextures; i++ )
	{
		[E setFragmentTexture:(D->Textures[i] ? D->Textures[i]->Texture : B->Black) atIndex:i];
		[E setFragmentSamplerState:Sampler(B,D->SamplerFlags[i]) atIndex:i];
	}

	static const MTLPrimitiveType Types[] = { MTLPrimitiveTypeTriangle, MTLPrimitiveTypeTriangleStrip, MTLPrimitiveTypeLine, MTLPrimitiveTypePoint };
	MTLPrimitiveType	Type = Types[D->Primitive];
	NSUInteger			Instances = D->Instances > 0 ? D->Instances : 1;
	if( D->Indices )
	{
		id<MTLBuffer>	Indices = D->Indices->Buffer;
		int				Offset = D->IndexOffset;
		// Index offsets are aligned to four bytes, a 16 bit draw may start between.
		if( Offset % 4 )
		{
			FMetalBuffer* Copy;
			void* Dest = MetalTransient(B,D->Count * D->IndexSize,4,&Copy,&Offset);
			memcpy(Dest,(const unsigned char*)Indices.contents + D->IndexOffset,D->Count * D->IndexSize);
			Indices = Copy->Buffer;
		}
		[E drawIndexedPrimitives:Type indexCount:D->Count indexType:(D->IndexSize == 4 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16)
			indexBuffer:Indices indexBufferOffset:Offset instanceCount:Instances baseVertex:D->BaseVertex baseInstance:0];
	}
	else
		[E drawPrimitives:Type vertexStart:D->First vertexCount:D->Count instanceCount:Instances];
}
