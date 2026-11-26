// See MetalBackend.h. Built with ARC, so the Metal objects held here are released with their owners.

#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/CAMetalLayer.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_metal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <os/lock.h>
#include <pthread.h>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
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

// Shared with the background task that builds it, so the engine may let go of a program still building.
struct FMetalProgramState
{
	std::atomic<int>		Status{0};		// See MetalProgramReady.
	dispatch_semaphore_t	Done;
	id<MTLFunction>			Vertex,
							Fragment;
	unsigned				Attributes = 0;	// Bit per attribute the vertex function reads.
	std::string				Label;
	FMetalShaderResult		Layout;
	char					Error[4096] = "";
};

struct FMetalProgram
{
	std::shared_ptr<FMetalProgramState>	S;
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

// What the open encoder has bound, so a draw sets only what differs from the one before. Setting
// everything for every draw had the driver reload all of it, and copying the scene block and the
// uniforms to both stages, near 1.5KB a draw, was a tenth of a 16 bot match's main thread.
struct FMetalBound
{
	id<MTLRenderPipelineState>	Pipeline;
	id<MTLDepthStencilState>	DepthState;
	int							Cull;
	float						DepthBias,
								DepthSlope;
	MTLViewport					Viewport;
	MTLScissorRect				Scissor;
	id<MTLBuffer>				Streams[METAL_MAX_STREAMS];
	NSUInteger					StreamOffsets[METAL_MAX_STREAMS];
	id<MTLTexture>				Textures[METAL_MAX_TEXTURES];
	id<MTLSamplerState>			Samplers[METAL_MAX_TEXTURES];
	float						Defaults[METAL_MAX_ATTRIBUTES][4];
	std::vector<unsigned char>	Uniforms,
								Scene;
	bool						Valid,			// False, nothing is known to be bound.
								UniformsSet,
								SceneSet;

	void Reset()
	{
		Pipeline	= nil;
		DepthState	= nil;
		for( int i=0; i<METAL_MAX_STREAMS; i++ )
			Streams[i] = nil;
		for( int i=0; i<METAL_MAX_TEXTURES; i++ )
		{
			Textures[i] = nil;
			Samplers[i] = nil;
		}
		Valid = UniformsSet = SceneSet = false;
	}
};

// The attachments of the target draws go to, which pipeline states depend on.
struct FMetalFormats
{
	MTLPixelFormat	Color[METAL_MAX_COLOR_TARGETS];
	MTLPixelFormat	Depth;
	int				Samples;
};

// What the render thread carries out, in the order the game asked for it. Data lives in the arena.
struct FMetalCommand
{
	void	(*Run)(FMetalBackend* B,void* Data);
	void*	Data;
};

// Room for the commands' data, given back all at once when the render thread has caught up.
struct FMetalArena
{
	enum { CHUNK = 1 << 20 };
	std::vector<std::pair<char*,size_t>>	Chunks;
	size_t									Current = 0,
											Used = 0;

	void* Alloc(size_t Size)
	{
		Size = (Size + 15) & ~(size_t)15;
		while( Current < Chunks.size() && Used + Size > Chunks[Current].second )
		{
			Current++;
			Used = 0;
		}
		if( Current == Chunks.size() )
		{
			size_t Bytes = Size > CHUNK ? Size : CHUNK;
			Chunks.push_back(std::make_pair((char*)malloc(Bytes),Bytes));
			Used = 0;
		}
		void* Result = Chunks[Current].first + Used;
		Used += Size;
		return Result;
	}
	void Reset()
	{
		Current = Used = 0;
	}
	~FMetalArena()
	{
		for( auto& Chunk : Chunks )
			free(Chunk.first);
	}
};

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
	id<MTLTexture>				DrawableDepth = nil;
	bool						DrawableStarted = false;	// Its first pass of the frame has to clear it.
	id<MTLRenderCommandEncoder>	Encoder = nil;
	FMetalBound					Bound;
	FMetalTarget				Target = {};
	bool						TargetIsDrawable = true;
	FMetalFormats				Formats = {};
	int							Width = 0,		// The target's.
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
	std::unordered_map<std::string,id<MTLRenderPipelineState>>	ClearPipelines;
	id<MTLLibrary>				ClearLibrary = nil;

	dispatch_group_t			Compiles = dispatch_group_create();
	id<MTLFXSpatialScaler>		Scaler = nil;
	FMetalTexture				Upscaled = {};
	id<MTLFXTemporalScaler>		TemporalScaler = nil;
	FMetalTexture				TemporalUpscaled = {};

	std::string					PassName,		// What the next pass draws, see MetalSetPassName.
								GroupName;		// The debug group open in the encoder, empty for none.
	std::string					CapturePath;	// Where the next frame's GPU trace goes, empty for none.
	bool						Capturing = false;

	bool						CaptureRequested = false,
								Captured = false;
	id<MTLBuffer>				Capture = nil;
	int							CaptureWidth = 0,
								CaptureHeight = 0;
	std::string					CacheDirectory;
	// Pipeline states of former runs, each in a file of its own. Metal fails to save one it read and added to,
	// so this run's new states go into Archive, which is saved to a new file.
	NSMutableArray<id<MTLBinaryArchive>>*	Archives = nil;
	id<MTLBinaryArchive>		Archive = nil;
	bool						ArchiveChanged = false;
	// The render thread, see MetalSetRenderThread. Everything that encodes runs there while it is on,
	// what reads results or changes how frames go waits for it to catch up first.
	bool						FrameOpen = false;	// The game's side of the frame, between begin and end.
	bool						Threaded = false;
	std::thread					Worker;
	std::mutex					QueueLock;
	std::condition_variable		QueueWake,
								QueueDone;
	std::vector<FMetalCommand>	Pending,		// The game thread's, not handed over yet.
								Published;
	unsigned long long			Submitted = 0,
								Executed = 0;
	bool						Stopping = false;
	FMetalArena					Arena;
	os_unfair_lock				TransientLock = OS_UNFAIR_LOCK_INIT;
};

// Only one backend exists, the release functions find it here.
static FMetalBackend* GBackend = nullptr;

static void Publish(FMetalBackend* B)
{
	if( B->Pending.empty() )
		return;
	{
		std::lock_guard<std::mutex> Lock(B->QueueLock);
		B->Published.insert(B->Published.end(),B->Pending.begin(),B->Pending.end());
		B->Submitted += B->Pending.size();
	}
	B->Pending.clear();
	B->QueueWake.notify_one();
}

// Returns once the render thread carried out everything asked for so far.
static void Drain(FMetalBackend* B)
{
	if( !B->Threaded )
		return;
	Publish(B);
	std::unique_lock<std::mutex> Lock(B->QueueLock);
	B->QueueDone.wait(Lock,[B]{ return B->Executed == B->Submitted; });
	B->Arena.Reset();
}

// Runs Run at once without the render thread.
static void Push(FMetalBackend* B,void (*Run)(FMetalBackend*,void*),void* Data)
{
	if( !B->Threaded )
	{
		Run(B,Data);
		B->Arena.Reset();
		return;
	}
	B->Pending.push_back({ Run, Data });
	// Handed over in batches, waking the thread per command cost more than it saved.
	if( B->Pending.size() >= 32 )
		Publish(B);
}

static void WorkerMain(FMetalBackend* B)
{
	pthread_setname_np("MetalDrv render");
	std::vector<FMetalCommand> Work;
	for( ;; )
	{
		{
			std::unique_lock<std::mutex> Lock(B->QueueLock);
			B->QueueWake.wait(Lock,[B]{ return B->Stopping || !B->Published.empty(); });
			if( B->Published.empty() )
				return;
			Work.swap(B->Published);
		}
		@autoreleasepool
		{
			for( const FMetalCommand& Command : Work )
				Command.Run(B,Command.Data);
		}
		{
			std::lock_guard<std::mutex> Lock(B->QueueLock);
			B->Executed += Work.size();
		}
		B->QueueDone.notify_all();
		Work.clear();
	}
}

void MetalSetRenderThread(FMetalBackend* B,bool On)
{
	if( On == B->Threaded )
		return;
	Drain(B);
	if( On )
	{
		B->Stopping	= false;
		B->Threaded	= true;
		// The game thread's own class, the frame waits for it as much as for the game.
		B->Worker = std::thread([B]{ pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE,0); WorkerMain(B); });
	}
	else
	{
		{
			std::lock_guard<std::mutex> Lock(B->QueueLock);
			B->Stopping = true;
		}
		B->QueueWake.notify_one();
		B->Worker.join();
		B->Threaded = false;
	}
}

static void SetTargetNow(FMetalBackend* B,const FMetalTarget* Target);
static void EndFrameNow(FMetalBackend* B,bool Present);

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
		B->ClearLibrary = [Device newLibraryWithSource:[NSString stringWithUTF8String:ClearShaders] options:nil error:&Failure];

		if( Name && NameSize > 0 )
		{
			strncpy(Name,Device.name.UTF8String,NameSize - 1);
			Name[NameSize - 1] = 0;
		}
		GBackend = B;
		return B;
	}
}

void MetalDestroy(FMetalBackend* B)
{
	if( !B )
		return;
	MetalSetRenderThread(B,false);
	// The background compiles use the device.
	dispatch_group_wait(B->Compiles,DISPATCH_TIME_FOREVER);
	MetalSaveCache(B);
	MetalWaitIdle(B);
	SDL_Metal_DestroyView(B->View);
	if( GBackend == B )
		GBackend = nullptr;
	delete B;
}

bool MetalSupportsBC(FMetalBackend* B)
{
	return B->Device.supportsBCTextureCompression;
}

void MetalSetPresentMode(FMetalBackend* B,bool VSync,bool LowLatency)
{
	Drain(B);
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
	// The precache draws frames the engine locks and unlocks but never presents. Each held a frame slot, and
	// with one frame in flight the next waited for it forever, so a map loaded in game froze. Such a frame is
	// committed unseen.
	if( B->FrameOpen )
	{
		B->FrameOpen = false;
		Push(B,[](FMetalBackend* B,void*){ EndFrameNow(B,false); },nullptr);
	}
	// The render thread finishes the frame before, its encoding and present ran beside this frame's game.
	Drain(B);
	B->FrameOpen = false;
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
	if( !B->DrawableDepth || B->DrawableDepth.width != (NSUInteger)W || B->DrawableDepth.height != (NSUInteger)H )
	{
		MTLTextureDescriptor* Desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
		Desc.usage			= MTLTextureUsageRenderTarget;
		Desc.storageMode	= MTLStorageModePrivate;
		B->DrawableDepth = [B->Device newTextureWithDescriptor:Desc];
	}
	B->DrawableStarted = false;
	B->TargetIsDrawable = false;
	SetTargetNow(B,nullptr);

	// The frame slot is free, so the ring that frame used is too.
	FMetalRing& Ring = B->Rings[++B->Frame % RING_COUNT];
	Ring.Current	= 0;
	Ring.Used		= 0;

	// The capture starts before the frame's first command.
	if( B->CapturePath.size() )
	{
		MTLCaptureDescriptor* Capture = [MTLCaptureDescriptor new];
		Capture.captureObject	= B->Queue;
		Capture.destination		= MTLCaptureDestinationGPUTraceDocument;
		Capture.outputURL		= [NSURL fileURLWithPath:[NSString stringWithUTF8String:B->CapturePath.c_str()]];
		NSError* Failure = nil;
		B->Capturing = [[MTLCaptureManager sharedCaptureManager] startCaptureWithDescriptor:Capture error:&Failure];
		if( !B->Capturing )
			NSLog(@"MetalDrv: GPU capture failed: %@",Failure.localizedDescription);
		B->CapturePath.clear();
	}
	B->Commands = [B->Queue commandBuffer];
	B->Commands.label = [NSString stringWithFormat:@"UT2004 frame %u",B->Frame];
	dispatch_semaphore_t Slots = B->FrameSlots;
	[B->Commands addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(Slots); }];
	*Width = W;
	*Height = H;
	B->FrameOpen = true;
	return true;
}

static void EndEncoder(FMetalBackend* B)
{
	if( !B->Encoder )
		return;
	if( B->GroupName.size() )
		[B->Encoder popDebugGroup];
	B->GroupName.clear();
	[B->Encoder endEncoding];
	B->Encoder = nil;
}

static void SetPassNameNow(FMetalBackend* B,const char* Name)
{
	B->PassName = Name ? Name : "";
	if( !B->Encoder || B->PassName == B->GroupName )
		return;
	if( B->GroupName.size() )
		[B->Encoder popDebugGroup];
	B->GroupName = B->PassName;
	if( B->GroupName.size() )
		[B->Encoder pushDebugGroup:[NSString stringWithUTF8String:B->GroupName.c_str()]];
}

static MTLPixelFormat PixelFormat(int Format);

static void SetTargetNow(FMetalBackend* B,const FMetalTarget* Target)
{
	FMetalTarget New = {};
	if( Target )
		New = *Target;
	bool IsDrawable = Target == nullptr;
	if( IsDrawable == B->TargetIsDrawable && memcmp(&New,&B->Target,sizeof(New)) == 0 )
		return;
	if( B->Encoder )
	{
		EndEncoder(B);
	}
	B->Target			= New;
	B->TargetIsDrawable	= IsDrawable;
	// A clear asked for before belonged to the previous target.
	B->ClearColor = B->ClearDepth = false;

	memset(&B->Formats,0,sizeof(B->Formats));
	if( IsDrawable )
	{
		B->Formats.Color[0]	= MTLPixelFormatBGRA8Unorm;
		B->Formats.Depth	= MTLPixelFormatDepth32Float;
		B->Formats.Samples	= 1;
		B->Width			= (int)B->DrawableDepth.width;
		B->Height			= (int)B->DrawableDepth.height;
		return;
	}
	id<MTLTexture> Any = New.NumColors ? New.Color[0]->Texture : New.Depth ? New.Depth->Texture : nil;
	for( int i=0; i<New.NumColors; i++ )
		B->Formats.Color[i] = New.Color[i]->Texture.pixelFormat;
	B->Formats.Depth	= New.Depth ? New.Depth->Texture.pixelFormat : MTLPixelFormatInvalid;
	B->Formats.Samples	= Any ? (int)Any.sampleCount : 1;
	B->Width			= Any ? (int)Any.width : 0;
	B->Height			= Any ? (int)Any.height : 0;
}

// Opens a pass into the target, loading with the clear MetalClear left or keeping what is there.
static void BeginPass(FMetalBackend* B)
{
	if( B->Encoder )
		return;
	MTLRenderPassDescriptor* Pass = [MTLRenderPassDescriptor renderPassDescriptor];
	if( B->TargetIsDrawable )
	{
		// The drawable's contents are undefined until its first pass of the frame clears it.
		bool First = !B->DrawableStarted;
		B->DrawableStarted = true;
		Pass.colorAttachments[0].texture		= B->Drawable.texture;
		Pass.colorAttachments[0].loadAction		= B->ClearColor || First ? MTLLoadActionClear : MTLLoadActionLoad;
		Pass.colorAttachments[0].clearColor		= B->ClearColor ? B->ClearColorValue : MTLClearColorMake(0,0,0,1);
		Pass.colorAttachments[0].storeAction	= MTLStoreActionStore;
		Pass.depthAttachment.texture			= B->DrawableDepth;
		Pass.depthAttachment.loadAction			= B->ClearDepth || First ? MTLLoadActionClear : MTLLoadActionLoad;
		Pass.depthAttachment.clearDepth			= B->ClearDepth ? B->ClearDepthValue : 1.0;
		Pass.depthAttachment.storeAction		= MTLStoreActionStore;
	}
	else
	{
		const FMetalTarget& T = B->Target;
		for( int i=0; i<T.NumColors; i++ )
		{
			MTLRenderPassColorAttachmentDescriptor* Color = Pass.colorAttachments[i];
			Color.texture		= T.Color[i]->Texture;
			Color.loadAction	= B->ClearColor ? MTLLoadActionClear : MTLLoadActionLoad;
			// Extra targets clear to nothing, as cleared pixels reflect and bounce nothing.
			Color.clearColor	= i == 0 ? B->ClearColorValue : MTLClearColorMake(0,0,0,0);
			Color.storeAction	= T.Resolve[i] ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionStore;
			Color.resolveTexture = T.Resolve[i] ? T.Resolve[i]->Texture : nil;
		}
		if( T.Depth )
		{
			Pass.depthAttachment.texture		= T.Depth->Texture;
			Pass.depthAttachment.loadAction		= B->ClearDepth ? MTLLoadActionClear : MTLLoadActionLoad;
			Pass.depthAttachment.clearDepth		= B->ClearDepthValue;
			Pass.depthAttachment.storeAction	= T.DepthResolve ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionStore;
			Pass.depthAttachment.resolveTexture	= T.DepthResolve ? T.DepthResolve->Texture : nil;
			// Like a nearest blit of GL's multisampled depth.
			Pass.depthAttachment.depthResolveFilter = MTLMultisampleDepthResolveFilterSample0;
		}
	}
	B->Encoder = [B->Commands renderCommandEncoderWithDescriptor:Pass];
	if( B->PassName.size() )
		B->Encoder.label = [NSString stringWithUTF8String:B->PassName.c_str()];
	B->GroupName = B->PassName;
	if( B->GroupName.size() )
		[B->Encoder pushDebugGroup:B->Encoder.label];
	[B->Encoder setFrontFacingWinding:MTLWindingCounterClockwise];
	B->Bound.Reset();
	B->ClearColor = B->ClearDepth = false;
}

static void ClearNow(FMetalBackend* B,bool Color,float R,float G,float Bl,float A,bool Depth,float DepthValue,const int* Rect)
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
	if( X1 <= X0 || Y1 <= Y0 || !B->ClearLibrary )
		return;
	// The depth range does the depth, a target without depth has nothing to write it to.
	if( !Color && B->Formats.Depth == MTLPixelFormatInvalid )
		return;
	std::string Key((const char*)&B->Formats,sizeof(B->Formats));
	Key += Color ? "c" : "d";
	__strong id<MTLRenderPipelineState>& Clear = B->ClearPipelines[Key];
	if( !Clear )
	{
		MTLRenderPipelineDescriptor* Desc = [MTLRenderPipelineDescriptor new];
		Desc.vertexFunction		= [B->ClearLibrary newFunctionWithName:@"ClearVertex"];
		Desc.fragmentFunction	= [B->ClearLibrary newFunctionWithName:@"ClearFragment"];
		for( int i=0; i<METAL_MAX_COLOR_TARGETS; i++ )
		{
			Desc.colorAttachments[i].pixelFormat	= B->Formats.Color[i];
			Desc.colorAttachments[i].writeMask		= Color && i == 0 ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
		}
		Desc.depthAttachmentPixelFormat	= B->Formats.Depth;
		Desc.rasterSampleCount			= B->Formats.Samples;
		NSError* Failure = nil;
		Clear = [B->Device newRenderPipelineStateWithDescriptor:Desc error:&Failure];
		if( !Clear )
			return;
	}
	BeginPass(B);
	id<MTLRenderCommandEncoder> E = B->Encoder;
	[E setRenderPipelineState:Clear];
	[E setDepthStencilState:B->DepthStates[Depth && B->Formats.Depth != MTLPixelFormatInvalid ? 2 : 0]];
	[E setCullMode:MTLCullModeNone];
	[E setDepthBias:0.f slopeScale:0.f clamp:0.f];
	[E setViewport:(MTLViewport){ (double)X0, (double)Y0, (double)(X1 - X0), (double)(Y1 - Y0), DepthValue, DepthValue }];
	[E setScissorRect:(MTLScissorRect){ (NSUInteger)X0, (NSUInteger)Y0, (NSUInteger)(X1 - X0), (NSUInteger)(Y1 - Y0) }];
	float Value[4] = { R, G, Bl, A };
	[E setFragmentBytes:Value length:sizeof(Value) atIndex:0];
	[E drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	B->Bound.Reset();
}

// Without Present the frame is committed and its drawable dropped, which frees its slot all the same.
static void EndFrameNow(FMetalBackend* B,bool Present)
{
	if( !B->Commands )
		return;
	// A frame that never drew into the drawable still has to clear it.
	SetTargetNow(B,nullptr);
	BeginPass(B);
	EndEncoder(B);
	bool Capturing = Present && B->CaptureRequested && !B->Layer.framebufferOnly;
	if( Capturing )
	{
		id<MTLTexture> Source = B->Drawable.texture;
		B->CaptureWidth		= (int)Source.width;
		B->CaptureHeight	= (int)Source.height;
		NSUInteger Bytes = (NSUInteger)B->CaptureWidth * B->CaptureHeight * 4;
		if( !B->Capture || B->Capture.length < Bytes )
			B->Capture = [B->Device newBufferWithLength:Bytes options:MTLResourceStorageModeShared];
		id<MTLBlitCommandEncoder> Blit = [B->Commands blitCommandEncoder];
		[Blit copyFromTexture:Source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(Source.width,Source.height,1)
			toBuffer:B->Capture destinationOffset:0 destinationBytesPerRow:Source.width * 4 destinationBytesPerImage:Bytes];
		[Blit endEncoding];
	}
	id<MTLCommandBuffer> Commands = B->Commands;
	if( Present )
		[Commands presentDrawable:B->Drawable];
	[Commands commit];
	if( B->Capturing )
	{
		[[MTLCaptureManager sharedCaptureManager] stopCapture];
		B->Capturing = false;
	}
	B->Commands = nil;
	B->Drawable = nil;
	if( Capturing )
	{
		[Commands waitUntilCompleted];
		B->Captured = true;
		B->CaptureRequested = false;
		// Only the captured frame pays for a drawable the CPU can read.
		B->Layer.framebufferOnly = YES;
	}
}

bool MetalCaptureFrame(FMetalBackend* B,const char* Path,char* Error,int ErrorSize)
{
	if( ![[MTLCaptureManager sharedCaptureManager] supportsDestination:MTLCaptureDestinationGPUTraceDocument] )
	{
		// Metal reads it as it loads, before the game runs.
		snprintf(Error,ErrorSize,"Metal writes GPU traces only for a game started with MTL_CAPTURE_ENABLED=1 in its environment");
		return false;
	}
	Drain(B);
	B->CapturePath = Path;
	return true;
}

void MetalRequestCapture(FMetalBackend* B)
{
	Drain(B);
	// The layer hands out readable drawables from the next one on.
	B->Layer.framebufferOnly = NO;
	B->CaptureRequested = true;
	B->Captured = false;
}

bool MetalTakeCapture(FMetalBackend* B,int* Width,int* Height,const unsigned char** Pixels)
{
	Drain(B);
	if( !B->Captured )
		return false;
	B->Captured	= false;
	*Width		= B->CaptureWidth;
	*Height		= B->CaptureHeight;
	*Pixels		= (const unsigned char*)B->Capture.contents;
	return true;
}

void MetalWaitIdle(FMetalBackend* B)
{
	Drain(B);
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
// Released after the draws asked for before, which may still be waiting for the render thread.
void MetalReleaseBuffer(FMetalBuffer* Buffer)
{
	if( GBackend && GBackend->Threaded )
		Push(GBackend,[](FMetalBackend*,void* Data){ delete (FMetalBuffer*)Data; },Buffer);
	else
		delete Buffer;
}

void* MetalTransient(FMetalBackend* B,int Size,int Alignment,FMetalBuffer** Buffer,int* Offset)
{
	// Both threads take from the ring, the game for its vertices and the render thread for index copies.
	struct FGuard { os_unfair_lock* L; FGuard(os_unfair_lock* In) : L(In) { os_unfair_lock_lock(L); } ~FGuard() { os_unfair_lock_unlock(L); } } Guard(&B->TransientLock);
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
	case MPF_BC1:		return MTLPixelFormatBC1_RGBA;
	case MPF_BC2:		return MTLPixelFormatBC2_RGBA;
	case MPF_BC3:		return MTLPixelFormatBC3_RGBA;
	case MPF_RGBA8:		return MTLPixelFormatRGBA8Unorm;
	case MPF_RG8:		return MTLPixelFormatRG8Unorm;
	case MPF_RG11B10F:	return MTLPixelFormatRG11B10Float;
	case MPF_RGB10A2:	return MTLPixelFormatRGB10A2Unorm;
	case MPF_Depth:		return MTLPixelFormatDepth32Float;
	case MPF_R16F:		return MTLPixelFormatR16Float;
	case MPF_R32F:		return MTLPixelFormatR32Float;
	case MPF_RG16F:		return MTLPixelFormatRG16Float;
	case MPF_RGBA16F:	return MTLPixelFormatRGBA16Float;
	default:			return MTLPixelFormatBGRA8Unorm;
	}
}

FMetalTexture* MetalCreateTarget(FMetalBackend* B,EMetalPixelFormat Format,int Width,int Height,int Samples)
{
	MTLTextureDescriptor* Desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:PixelFormat(Format) width:(Width > 0 ? Width : 1) height:(Height > 0 ? Height : 1) mipmapped:NO];
	Desc.storageMode = MTLStorageModePrivate;
	if( Samples > 1 )
	{
		Desc.textureType	= MTLTextureType2DMultisample;
		Desc.sampleCount	= Samples;
		Desc.usage			= MTLTextureUsageRenderTarget;
	}
	else
		Desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	FMetalTexture* Texture = new FMetalTexture;
	Texture->Texture	= [B->Device newTextureWithDescriptor:Desc];
	Texture->Format		= Format;
	return Texture;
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

void MetalUploadFloats(FMetalTexture* Texture,int X,int Y,int Width,int Height,const float* Data)
{
	if( Texture->Format == MPF_R32F )
	{
		[Texture->Texture replaceRegion:MTLRegionMake2D(X,Y,Width,Height) mipmapLevel:0 withBytes:Data bytesPerRow:Width * sizeof(float)];
		return;
	}
	std::vector<__fp16> Half(Width * Height);
	for( size_t i=0; i<Half.size(); i++ )
		Half[i] = (__fp16)Data[i];
	[Texture->Texture replaceRegion:MTLRegionMake2D(X,Y,Width,Height) mipmapLevel:0 withBytes:Half.data() bytesPerRow:Width * sizeof(__fp16)];
}

void MetalReleaseTexture(FMetalTexture* Texture)
{
	if( GBackend && GBackend->Threaded )
		Push(GBackend,[](FMetalBackend*,void* Data){ delete (FMetalTexture*)Data; },Texture);
	else
		delete Texture;
}

static void MakeDirectories(const std::string& Path)
{
	for( size_t At = Path.find('/',1); At != std::string::npos; At = Path.find('/',At + 1) )
		mkdir(Path.substr(0,At).c_str(),0755);
	mkdir(Path.c_str(),0755);
}

void MetalSetCacheDirectory(FMetalBackend* B,const char* Directory)
{
	Drain(B);
	@autoreleasepool
	{
		B->CacheDirectory = Directory;
		MakeDirectories(B->CacheDirectory);
		NSString*		Folder = [NSString stringWithUTF8String:B->CacheDirectory.c_str()];
		NSFileManager*	Files = [NSFileManager defaultManager];
		B->Archives = [NSMutableArray array];
		for( NSString* Name in [Files contentsOfDirectoryAtPath:Folder error:nil] )
		{
			if( ![Name hasPrefix:@"Pipelines"] || ![Name hasSuffix:@".metalarchive"] )
				continue;
			MTLBinaryArchiveDescriptor* Desc = [MTLBinaryArchiveDescriptor new];
			Desc.url = [NSURL fileURLWithPath:[Folder stringByAppendingPathComponent:Name]];
			NSError* Failure = nil;
			id<MTLBinaryArchive> Archive = [B->Device newBinaryArchiveWithDescriptor:Desc error:&Failure];
			if( Archive )
				[B->Archives addObject:Archive];
			else
				// Another OS or GPU wrote it.
				[Files removeItemAtURL:Desc.url error:nil];
		}
		NSError* Failure = nil;
		B->Archive = [B->Device newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&Failure];
		B->ArchiveChanged = false;
	}
}

void MetalSaveCache(FMetalBackend* B)
{
	Drain(B);
	if( !B->Archive || !B->ArchiveChanged )
		return;
	@autoreleasepool
	{
		NSString* Name = [NSString stringWithFormat:@"Pipelines-%@.metalarchive",[[NSUUID UUID] UUIDString]];
		NSURL* URL = [NSURL fileURLWithPath:[[NSString stringWithUTF8String:B->CacheDirectory.c_str()] stringByAppendingPathComponent:Name]];
		NSError* Failure = nil;
		if( ![B->Archive serializeToURL:URL error:&Failure] )
			NSLog(@"MetalDrv: saving the pipeline archive failed: %@",Failure.localizedDescription);
		// Saved or not, it starts over, the next save would repeat what this one wrote.
		[B->Archives addObject:B->Archive];
		B->Archive = [B->Device newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&Failure];
		B->ArchiveChanged = false;
	}
}

// A cache file holds the result's fixed part with its sources after it. Another build of the
// translator has another struct size or tag in the name, see MetalDrv's BuildProgram.
static const char CacheMagic[8] = { 'U','T','M','S','L','1','\n',0 };

static bool LoadTranslation(const std::string& File,FMetalShaderResult* Result)
{
	FILE* In = fopen(File.c_str(),"rb");
	if( !In )
		return false;
	char Magic[8];
	unsigned Size = 0;
	bool Ok = fread(Magic,1,8,In) == 8 && memcmp(Magic,CacheMagic,8) == 0
		&& fread(&Size,sizeof(Size),1,In) == 1 && Size == sizeof(*Result)
		&& fread(Result,sizeof(*Result),1,In) == 1;
	for( int Stage=0; Stage<MSS_Max; Stage++ )
		Result->Source[Stage] = nullptr;
	for( int Stage=0; Ok && Stage<MSS_Max; Stage++ )
	{
		unsigned Length = 0;
		Ok = fread(&Length,sizeof(Length),1,In) == 1 && Length < (64u << 20);
		if( Ok )
		{
			Result->Source[Stage] = (char*)malloc(Length + 1);
			Ok = fread(Result->Source[Stage],1,Length,In) == Length;
			Result->Source[Stage][Length] = 0;
		}
	}
	fclose(In);
	if( !Ok )
		MetalFreeShaderResult(Result);
	return Ok;
}

static void SaveTranslation(const std::string& File,const FMetalShaderResult* Result)
{
	// Written beside it and renamed, so a run that stops halfway leaves no broken file.
	std::string Temporary = File + ".tmp";
	FILE* Out = fopen(Temporary.c_str(),"wb");
	if( !Out )
		return;
	FMetalShaderResult Fixed = *Result;
	for( int Stage=0; Stage<MSS_Max; Stage++ )
		Fixed.Source[Stage] = nullptr;
	unsigned Size = sizeof(Fixed);
	bool Ok = fwrite(CacheMagic,1,8,Out) == 8 && fwrite(&Size,sizeof(Size),1,Out) == 1 && fwrite(&Fixed,sizeof(Fixed),1,Out) == 1;
	for( int Stage=0; Ok && Stage<MSS_Max; Stage++ )
	{
		unsigned Length = (unsigned)strlen(Result->Source[Stage]);
		Ok = fwrite(&Length,sizeof(Length),1,Out) == 1 && fwrite(Result->Source[Stage],1,Length,Out) == Length;
	}
	Ok = fclose(Out) == 0 && Ok;
	if( Ok )
		rename(Temporary.c_str(),File.c_str());
	else
		remove(Temporary.c_str());
}

FMetalProgram* MetalStartProgram(FMetalBackend* B,const char* VertexGLSL,const char* FragmentGLSL,const char* const* Attributes,int NumAttributes,unsigned FragmentOutputs,bool FlipY,const char* CacheFile)
{
	std::shared_ptr<FMetalProgramState> S = std::make_shared<FMetalProgramState>();
	S->Done = dispatch_semaphore_create(0);
	memset(&S->Layout,0,sizeof(S->Layout));
	FMetalProgram* Program = new FMetalProgram;
	Program->S = S;

	std::string Vertex(VertexGLSL), Fragment(FragmentGLSL), File(CacheFile ? CacheFile : "");
	std::vector<std::string> Names(Attributes,Attributes + NumAttributes);
	id<MTLDevice> Device = B->Device;
	dispatch_group_async(B->Compiles,dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
		@autoreleasepool
		{
			FMetalShaderResult* Result = new FMetalShaderResult;
			bool Ok = File.size() && LoadTranslation(File,Result);
			if( !Ok )
			{
				std::vector<const char*> Pointers;
				for( const std::string& Name : Names )
					Pointers.push_back(Name.c_str());
				Ok = MetalTranslateShaders(Vertex.c_str(),Fragment.c_str(),Pointers.data(),(int)Pointers.size(),FragmentOutputs,FlipY,Result);
				if( Ok && File.size() )
					SaveTranslation(File,Result);
				else if( !Ok )
					snprintf(S->Error,sizeof(S->Error),"%s",Result->Error);
			}
			if( Ok )
			{
				// The OS keeps compiled functions by their source, later runs find them there.
				MTLCompileOptions* Options = [MTLCompileOptions new];
				// ANGLE leaves Metal's fast math on, so OpenGLDrv on a Mac looks like this. Relaxed is as fast here and keeps
				// NaN and infinity, which the fog's far distances reach. Safe math took twice as long for the whole chain.
				if( @available(macOS 15.0,*) )
					Options.mathMode = MTLMathModeRelaxed;
				else
					Options.fastMathEnabled = YES;
				id<MTLFunction> Functions[2];
				for( int i=0; Ok && i<2; i++ )
				{
					NSError* Failure = nil;
					id<MTLLibrary> Library = [Device newLibraryWithSource:[NSString stringWithUTF8String:Result->Source[i]] options:Options error:&Failure];
					Functions[i] = Library ? [Library newFunctionWithName:@"main0"] : nil;
					if( !Functions[i] )
					{
						snprintf(S->Error,sizeof(S->Error),"%s shader: %s",i ? "Fragment" : "Vertex",Failure ? Failure.localizedDescription.UTF8String : "no main0");
						Ok = false;
					}
				}
				if( Ok )
				{
					S->Vertex	= Functions[0];
					S->Fragment	= Functions[1];
					for( MTLVertexAttribute* Attribute in Functions[0].vertexAttributes )
						if( Attribute.active && Attribute.attributeIndex < METAL_MAX_ATTRIBUTES )
							S->Attributes |= 1u << Attribute.attributeIndex;
				}
				MetalFreeShaderResult(Result);
				S->Layout = *Result;
			}
			delete Result;
			S->Status.store(Ok ? 1 : -1,std::memory_order_release);
			dispatch_semaphore_signal(S->Done);
		}
	});
	return Program;
}

int MetalProgramReady(FMetalProgram* Program,bool Wait)
{
	int Status = Program->S->Status.load(std::memory_order_acquire);
	if( Status == 0 && Wait )
	{
		// Signalled again, so the next wait does not block.
		dispatch_semaphore_wait(Program->S->Done,DISPATCH_TIME_FOREVER);
		dispatch_semaphore_signal(Program->S->Done);
		Status = Program->S->Status.load(std::memory_order_acquire);
	}
	return Status;
}

const FMetalShaderResult* MetalProgramLayout(FMetalProgram* Program)
{
	return &Program->S->Layout;
}

const char* MetalProgramError(FMetalProgram* Program)
{
	return Program->S->Error;
}

void MetalReleaseProgram(FMetalProgram* Program)
{
	if( GBackend && GBackend->Threaded )
		Push(GBackend,[](FMetalBackend*,void* Data){ delete (FMetalProgram*)Data; },Program);
	else
		delete Program;
}

void MetalSetProgramLabel(FMetalProgram* Program,const char* Label)
{
	// Read when a pipeline is made, which waits for the build to finish.
	Program->S->Label = Label ? Label : "";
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
	bool					Blend,
							SeparateAlpha;
	unsigned char			MaskOff[METAL_MAX_COLOR_TARGETS];
	unsigned char			SrcBlend,
							DstBlend,
							SrcAlphaBlend,
							DstAlphaBlend;
	FMetalFormats			Formats;
};

static id<MTLRenderPipelineState> Pipeline(FMetalBackend* B,const FMetalDraw* D)
{
	FPipelineKey Key;
	memset(&Key,0,sizeof(Key));
	Key.Program = D->Program;
	for( int i=0; i<METAL_MAX_ATTRIBUTES; i++ )
		if( D->Program->S->Attributes & (1u << i) )
			Key.Attributes[i] = D->Attributes[i];
	for( int i=0; i<D->NumStreams; i++ )
	{
		Key.Strides[i] = D->Streams[i].Stride;
		if( D->Streams[i].PerInstance )
			Key.PerInstance |= 1 << i;
	}
	Key.Blend		= D->Blend;
	memcpy(Key.MaskOff,D->MaskOff,sizeof(Key.MaskOff));
	Key.SrcBlend	= D->Blend ? D->SrcBlend : 0;
	Key.DstBlend	= D->Blend ? D->DstBlend : 0;
	Key.SeparateAlpha	= D->Blend && D->SeparateAlpha;
	Key.SrcAlphaBlend	= Key.SeparateAlpha ? D->SrcAlphaBlend : Key.SrcBlend;
	Key.DstAlphaBlend	= Key.SeparateAlpha ? D->DstAlphaBlend : Key.DstBlend;
	Key.Formats		= B->Formats;
	std::string Bytes((const char*)&Key,sizeof(Key));
	auto Found = B->Pipelines.find(Bytes);
	if( Found != B->Pipelines.end() )
		return Found->second;

	@autoreleasepool
	{
		MTLRenderPipelineDescriptor* Desc = [MTLRenderPipelineDescriptor new];
		Desc.vertexFunction		= D->Program->S->Vertex;
		Desc.fragmentFunction	= D->Program->S->Fragment;
		MTLVertexDescriptor* Vertex = [MTLVertexDescriptor vertexDescriptor];
		bool UsesDefaults = false;
		for( int i=0; i<METAL_MAX_ATTRIBUTES; i++ )
		{
			if( !(D->Program->S->Attributes & (1u << i)) )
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
		// GL blends every draw buffer alike.
		for( int i=0; i<METAL_MAX_COLOR_TARGETS; i++ )
		{
			MTLRenderPipelineColorAttachmentDescriptor* Color = Desc.colorAttachments[i];
			Color.pixelFormat = Key.Formats.Color[i];
			unsigned Off = Key.MaskOff[i];
			Color.writeMask = ((Off & MCH_Red) ? 0 : MTLColorWriteMaskRed) | ((Off & MCH_Green) ? 0 : MTLColorWriteMaskGreen)
				| ((Off & MCH_Blue) ? 0 : MTLColorWriteMaskBlue) | ((Off & MCH_Alpha) ? 0 : MTLColorWriteMaskAlpha);
			if( Key.Blend && Color.pixelFormat != MTLPixelFormatInvalid )
			{
				Color.blendingEnabled				= YES;
				Color.sourceRGBBlendFactor			= BlendFactors[Key.SrcBlend];
				Color.destinationRGBBlendFactor		= BlendFactors[Key.DstBlend];
				Color.sourceAlphaBlendFactor		= BlendFactors[Key.SrcAlphaBlend];
				Color.destinationAlphaBlendFactor	= BlendFactors[Key.DstAlphaBlend];
			}
		}
		Desc.depthAttachmentPixelFormat	= Key.Formats.Depth;
		Desc.rasterSampleCount			= Key.Formats.Samples > 0 ? Key.Formats.Samples : 1;
		if( D->Program->S->Label.size() )
			Desc.label = [NSString stringWithUTF8String:D->Program->S->Label.c_str()];

		// A state a former run compiled comes out of its archive. Only one none of them has is added to this run's,
		// adding does not look into the others and every run would save everything again.
		NSError* Failure = nil;
		id<MTLRenderPipelineState> State = nil;
		if( B->Archives.count )
		{
			Desc.binaryArchives = B->Archives;
			State = [B->Device newRenderPipelineStateWithDescriptor:Desc options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:nil];
		}
		if( !State )
		{
			Desc.binaryArchives = nil;
			State = [B->Device newRenderPipelineStateWithDescriptor:Desc error:&Failure];
			if( !State )
				NSLog(@"MetalDrv: pipeline failed: %@",Failure.localizedDescription);
			else if( B->Archive && [B->Archive addRenderPipelineFunctionsWithDescriptor:Desc error:&Failure] )
				B->ArchiveChanged = true;
		}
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

static void DrawNow(FMetalBackend* B,const FMetalDraw* D)
{
	if( !B->Commands || !D->Program || D->Count <= 0 || D->Program->S->Status.load(std::memory_order_acquire) != 1 )
		return;
	id<MTLRenderPipelineState> State = Pipeline(B,D);
	if( !State )
		return;
	// Opened even for a draw that covers nothing, which carries out a clear left for the target.
	BeginPass(B);
	// The scissor stays within the drawable, the viewport may not.
	int X0 = D->Viewport[0] < 0 ? 0 : D->Viewport[0], Y0 = D->Viewport[1] < 0 ? 0 : D->Viewport[1];
	int X1 = D->Viewport[0] + D->Viewport[2], Y1 = D->Viewport[1] + D->Viewport[3];
	X1 = X1 > B->Width ? B->Width : X1;
	Y1 = Y1 > B->Height ? B->Height : Y1;
	if( X1 <= X0 || Y1 <= Y0 )
		return;
	id<MTLRenderCommandEncoder> E = B->Encoder;
	FMetalBound& Bound = B->Bound;
	if( State != Bound.Pipeline )
	{
		[E setRenderPipelineState:State];
		Bound.Pipeline = State;
	}
	// A target without depth draws as if it always passed.
	bool HasDepth = B->Formats.Depth != MTLPixelFormatInvalid;
	id<MTLDepthStencilState> DepthState = B->DepthStates[HasDepth ? (D->DepthTest ? 1 : 0) | (D->DepthWrite ? 2 : 0) : 0];
	if( DepthState != Bound.DepthState )
	{
		[E setDepthStencilState:DepthState];
		Bound.DepthState = DepthState;
	}
	MTLViewport		Viewport = { (double)D->Viewport[0], (double)D->Viewport[1], (double)D->Viewport[2], (double)D->Viewport[3], D->DepthNear, D->DepthFar };
	MTLScissorRect	Scissor = { (NSUInteger)X0, (NSUInteger)Y0, (NSUInteger)(X1 - X0), (NSUInteger)(Y1 - Y0) };
	if( !Bound.Valid || D->Cull != Bound.Cull )
		[E setCullMode:D->Cull == MC_Front ? MTLCullModeFront : D->Cull == MC_Back ? MTLCullModeBack : MTLCullModeNone];
	if( !Bound.Valid || D->DepthBias != Bound.DepthBias || D->DepthSlope != Bound.DepthSlope )
		[E setDepthBias:D->DepthBias slopeScale:D->DepthSlope clamp:0.f];
	if( !Bound.Valid || memcmp(&Viewport,&Bound.Viewport,sizeof(Viewport)) != 0 )
		[E setViewport:Viewport];
	if( !Bound.Valid || memcmp(&Scissor,&Bound.Scissor,sizeof(Scissor)) != 0 )
		[E setScissorRect:Scissor];
	if( !Bound.Valid || memcmp(D->Defaults,Bound.Defaults,sizeof(D->Defaults)) != 0 )
	{
		[E setVertexBytes:D->Defaults length:sizeof(D->Defaults) atIndex:DEFAULTS_BUFFER];
		memcpy(Bound.Defaults,D->Defaults,sizeof(D->Defaults));
	}
	Bound.Cull			= D->Cull;
	Bound.DepthBias		= D->DepthBias;
	Bound.DepthSlope	= D->DepthSlope;
	Bound.Viewport		= Viewport;
	Bound.Scissor		= Scissor;
	Bound.Valid			= true;

	for( int i=0; i<D->NumStreams; i++ )
	{
		id<MTLBuffer>	Buffer = D->Streams[i].Buffer->Buffer;
		NSUInteger		At = (NSUInteger)D->Streams[i].Offset;
		if( Buffer != Bound.Streams[i] )
			[E setVertexBuffer:Buffer offset:At atIndex:METAL_FIRST_VERTEX_BUFFER + i];
		else if( At != Bound.StreamOffsets[i] )
			[E setVertexBufferOffset:At atIndex:METAL_FIRST_VERTEX_BUFFER + i];
		Bound.Streams[i]		= Buffer;
		Bound.StreamOffsets[i]	= At;
	}
	// Both stages read the same copy, the bindings outlast a change of pipeline.
	auto SetBytes = [&](const void* Data,int Size,std::vector<unsigned char>& Last,bool& Set,int Index)
	{
		if( Size <= 0 || (Set && Last.size() == (size_t)Size && memcmp(Last.data(),Data,Size) == 0) )
			return;
		[E setVertexBytes:Data length:Size atIndex:Index];
		[E setFragmentBytes:Data length:Size atIndex:Index];
		Last.assign((const unsigned char*)Data,(const unsigned char*)Data + Size);
		Set = true;
	};
	SetBytes(D->Uniforms,D->UniformSize,Bound.Uniforms,Bound.UniformsSet,METAL_UNIFORM_BUFFER);
	SetBytes(D->Scene,D->SceneSize,Bound.Scene,Bound.SceneSet,METAL_SCENE_BUFFER);
	for( int i=0; i<D->NumTextures; i++ )
	{
		id<MTLTexture>		Texture = D->Textures[i] ? D->Textures[i]->Texture : B->Black;
		id<MTLSamplerState>	Sampled = Sampler(B,D->SamplerFlags[i]);
		if( Texture != Bound.Textures[i] )
		{
			[E setFragmentTexture:Texture atIndex:i];
			Bound.Textures[i] = Texture;
		}
		if( Sampled != Bound.Samplers[i] )
		{
			[E setFragmentSamplerState:Sampled atIndex:i];
			Bound.Samplers[i] = Sampled;
		}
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

bool MetalSupportsUpscaling(FMetalBackend* B)
{
	return [MTLFXSpatialScalerDescriptor supportsDevice:B->Device];
}

FMetalTexture* MetalUpscale(FMetalBackend* B,FMetalTexture* Input,int Width,int Height)
{
	if( !B->FrameOpen )
		return nullptr;
	id<MTLTexture> In = Input->Texture;
	if( !B->Scaler || B->Scaler.inputWidth != In.width || B->Scaler.inputHeight != In.height
	||	B->Scaler.outputWidth != (NSUInteger)Width || B->Scaler.outputHeight != (NSUInteger)Height || B->Scaler.colorTextureFormat != In.pixelFormat )
	{
		MTLFXSpatialScalerDescriptor* Desc = [MTLFXSpatialScalerDescriptor new];
		Desc.inputWidth				= In.width;
		Desc.inputHeight			= In.height;
		Desc.outputWidth			= Width;
		Desc.outputHeight			= Height;
		Desc.colorTextureFormat		= In.pixelFormat;
		Desc.outputTextureFormat	= In.pixelFormat;
		// The composite's output is gamma encoded already.
		Desc.colorProcessingMode	= MTLFXSpatialScalerColorProcessingModePerceptual;
		B->Scaler = [Desc newSpatialScalerWithDevice:B->Device];
		if( !B->Scaler )
			return nullptr;
		MTLTextureDescriptor* Out = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:In.pixelFormat width:Width height:Height mipmapped:NO];
		Out.usage		= B->Scaler.outputTextureUsage | MTLTextureUsageShaderRead;
		Out.storageMode	= MTLStorageModePrivate;
		B->Upscaled.Texture	= [B->Device newTextureWithDescriptor:Out];
		B->Upscaled.Format	= Input->Format;
	}
	// Encoded with the draws before, the scaler was made here as no frame of the render thread's uses it.
	Push(B,[](FMetalBackend* B,void* Data)
	{
		id<MTLTexture> In = ((FMetalTexture*)Data)->Texture;
		// The scaler encodes passes of its own.
		if( B->Encoder )
			EndEncoder(B);
		B->Scaler.colorTexture			= In;
		B->Scaler.outputTexture			= B->Upscaled.Texture;
		B->Scaler.inputContentWidth		= In.width;
		B->Scaler.inputContentHeight	= In.height;
		[B->Commands pushDebugGroup:@"MetalFX upscale"];
		[B->Scaler encodeToCommandBuffer:B->Commands];
		[B->Commands popDebugGroup];
	},Input);
	return &B->Upscaled;
}

/*-----------------------------------------------------------------------------
	What the game calls, carried out on the render thread when it is on.
-----------------------------------------------------------------------------*/

void MetalSetPassName(FMetalBackend* B,const char* Name)
{
	size_t Length = Name ? strlen(Name) : 0;
	char* Copy = (char*)B->Arena.Alloc(Length + 1);
	memcpy(Copy,Name ? Name : "",Length + 1);
	Push(B,[](FMetalBackend* B,void* Data){ SetPassNameNow(B,(const char*)Data); },Copy);
}

void MetalSetTarget(FMetalBackend* B,const FMetalTarget* Target)
{
	struct FArgs { bool Drawable; FMetalTarget Target; };
	FArgs* Args = (FArgs*)B->Arena.Alloc(sizeof(FArgs));
	Args->Drawable = Target == nullptr;
	if( Target )
		Args->Target = *Target;
	Push(B,[](FMetalBackend* B,void* Data){ FArgs* Args = (FArgs*)Data; SetTargetNow(B,Args->Drawable ? nullptr : &Args->Target); },Args);
}

void MetalClear(FMetalBackend* B,bool Color,float R,float G,float Bl,float A,bool Depth,float DepthValue,const int* Rect)
{
	if( !B->FrameOpen )
		return;
	struct FArgs { bool Color, Depth; float R, G, Bl, A, DepthValue; int Rect[4]; };
	FArgs* Args = (FArgs*)B->Arena.Alloc(sizeof(FArgs));
	*Args = { Color, Depth, R, G, Bl, A, DepthValue, { Rect[0], Rect[1], Rect[2], Rect[3] } };
	Push(B,[](FMetalBackend* B,void* Data){ FArgs* a = (FArgs*)Data; ClearNow(B,a->Color,a->R,a->G,a->Bl,a->A,a->Depth,a->DepthValue,a->Rect); },Args);
}

// The draw is copied with the uniforms and the scene block it points to, which the game reuses.
void MetalDraw(FMetalBackend* B,const FMetalDraw* D)
{
	if( !B->FrameOpen )
		return;
	if( !B->Threaded )
	{
		DrawNow(B,D);
		return;
	}
	int UniformSize = D->UniformSize > 0 ? (D->UniformSize + 15) & ~15 : 0, SceneSize = D->SceneSize > 0 ? D->SceneSize : 0;
	FMetalDraw* Copy = (FMetalDraw*)B->Arena.Alloc(sizeof(FMetalDraw) + UniformSize + SceneSize);
	memcpy(Copy,D,sizeof(FMetalDraw));
	unsigned char* Bytes = (unsigned char*)(Copy + 1);
	if( D->UniformSize > 0 )
	{
		memcpy(Bytes,D->Uniforms,D->UniformSize);
		Copy->Uniforms = Bytes;
	}
	if( SceneSize )
	{
		memcpy(Bytes + UniformSize,D->Scene,SceneSize);
		Copy->Scene = Bytes + UniformSize;
	}
	Push(B,[](FMetalBackend* B,void* Data){ DrawNow(B,(const FMetalDraw*)Data); },Copy);
}

void MetalEndFrame(FMetalBackend* B)
{
	if( !B->FrameOpen )
		return;
	B->FrameOpen = false;
	Push(B,[](FMetalBackend* B,void*){ EndFrameNow(B,true); },nullptr);
	Publish(B);
}

bool MetalSupportsTemporalUpscaling(FMetalBackend* B)
{
	return [MTLFXTemporalScalerDescriptor supportsDevice:B->Device];
}

FMetalTexture* MetalUpscaleTemporal(FMetalBackend* B,FMetalTexture* Input,FMetalTexture* Depth,FMetalTexture* Motion,int Width,int Height,float JitterX,float JitterY,bool Reset)
{
	if( !B->FrameOpen )
		return nullptr;
	id<MTLTexture> In = Input->Texture;
	id<MTLFXTemporalScaler> Scaler = B->TemporalScaler;
	if( !Scaler || Scaler.inputWidth != In.width || Scaler.inputHeight != In.height || Scaler.outputWidth != (NSUInteger)Width || Scaler.outputHeight != (NSUInteger)Height
	||	Scaler.colorTextureFormat != In.pixelFormat || Scaler.depthTextureFormat != Depth->Texture.pixelFormat || Scaler.motionTextureFormat != Motion->Texture.pixelFormat )
	{
		MTLFXTemporalScalerDescriptor* Desc = [MTLFXTemporalScalerDescriptor new];
		Desc.inputWidth				= In.width;
		Desc.inputHeight			= In.height;
		Desc.outputWidth			= Width;
		Desc.outputHeight			= Height;
		Desc.colorTextureFormat		= In.pixelFormat;
		Desc.depthTextureFormat		= Depth->Texture.pixelFormat;
		Desc.motionTextureFormat	= Motion->Texture.pixelFormat;
		Desc.outputTextureFormat	= In.pixelFormat;
		Desc.autoExposureEnabled	= NO;
		// The world's size follows the resolution scale and the window, a new scaler per size is made.
		Scaler = B->TemporalScaler = [Desc newTemporalScalerWithDevice:B->Device];
		if( !Scaler )
			return nullptr;
		MTLTextureDescriptor* Out = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:In.pixelFormat width:Width height:Height mipmapped:NO];
		Out.usage		= Scaler.outputTextureUsage | MTLTextureUsageShaderRead;
		Out.storageMode	= MTLStorageModePrivate;
		B->TemporalUpscaled.Texture	= [B->Device newTextureWithDescriptor:Out];
		B->TemporalUpscaled.Format	= Input->Format;
		Reset = true;
	}
	struct FArgs { FMetalTexture *Input, *Depth, *Motion; float JitterX, JitterY; bool Reset; };
	FArgs* Args = (FArgs*)B->Arena.Alloc(sizeof(FArgs));
	*Args = { Input, Depth, Motion, JitterX, JitterY, Reset };
	Push(B,[](FMetalBackend* B,void* Data)
	{
		FArgs* A = (FArgs*)Data;
		id<MTLFXTemporalScaler> Scaler = B->TemporalScaler;
		if( B->Encoder )
			EndEncoder(B);
		Scaler.colorTexture			= A->Input->Texture;
		Scaler.depthTexture			= A->Depth->Texture;
		Scaler.motionTexture		= A->Motion->Texture;
		Scaler.outputTexture		= B->TemporalUpscaled.Texture;
		Scaler.inputContentWidth	= A->Input->Texture.width;
		Scaler.inputContentHeight	= A->Input->Texture.height;
		Scaler.jitterOffsetX		= A->JitterX;
		Scaler.jitterOffsetY		= A->JitterY;
		Scaler.motionVectorScaleX	= 1.f;
		Scaler.motionVectorScaleY	= 1.f;
		Scaler.reset				= A->Reset;
		Scaler.depthReversed		= NO;
		[B->Commands pushDebugGroup:@"MetalFX temporal upscale"];
		[Scaler encodeToCommandBuffer:B->Commands];
		[B->Commands popDebugGroup];
	},Args);
	return &B->TemporalUpscaled;
}
