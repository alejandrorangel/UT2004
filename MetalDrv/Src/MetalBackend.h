// The Metal side of MetalDrv, behind plain C++ types. MetalBackend.mm is Objective-C++ and never sees the
// engine headers, whose -fshort-wchar, 4-byte packing and NULL break the Apple frameworks, and the engine
// side never sees Metal. Everything crosses as opaque handles, ints, floats and byte pointers.
//
// The engine side describes each draw completely in an FMetalDraw, the backend keeps the pipeline,
// depth and sampler states for them and encodes it.

#ifndef HEADER_METALBACKEND
#define HEADER_METALBACKEND

#include "MetalShader.h"

struct SDL_Window;
struct FMetalBackend;
struct FMetalBuffer;
struct FMetalTexture;
struct FMetalProgram;

enum
{
	METAL_MAX_ATTRIBUTES	= 16,
	METAL_MAX_STREAMS		= 9,	// Eight vertex streams and the instances.
	METAL_MAX_TEXTURES		= METAL_MAX_SHADER_TEXTURES,
	METAL_MAX_COLOR_TARGETS	= 4,
};

// Creates the device, the queue and the CAMetalLayer of the window, which needs SDL_WINDOW_METAL.
// Name receives the GPU's name. NULL when the window has no Metal view or the Mac has no Metal device.
FMetalBackend* MetalCreate(SDL_Window* Window,char* Name,int NameSize);
void MetalDestroy(FMetalBackend* B);
bool MetalSupportsBC(FMetalBackend* B);

// Without vsync the layer presents as soon as a frame is done. With LowLatency only one frame is in
// flight, the CPU waits for the GPU like OpenGLDrv's ReduceMouseLag fence, otherwise two are.
void MetalSetPresentMode(FMetalBackend* B,bool VSync,bool LowLatency);
// With it on, what encodes is queued and carried out in order on a thread of its own, beside the game.
// Calls that read back or change how frames go wait for it to catch up.
void MetalSetRenderThread(FMetalBackend* B,bool On);

// Waits for a free frame slot and takes the layer's next drawable at the window's pixel size, which
// Width and Height receive. False when there is none to draw into, like a minimised window.
bool MetalBeginFrame(FMetalBackend* B,int* Width,int* Height);
// Clears the parts asked for within Rect, in the target's pixels from the top left. A clear of the whole
// target before its pass's first draw is the load action, others are drawn.
void MetalClear(FMetalBackend* B,bool Color,float R,float G,float Bl,float A,bool Depth,float DepthValue,const int* Rect);
// Ends the open pass, presents the drawable and commits the frame.
void MetalEndFrame(FMetalBackend* B);
// Blocks until the GPU finished all committed work, before resources go away.
void MetalWaitIdle(FMetalBackend* B);
// Names what the following passes draw, for Xcode's GPU capture and Instruments: the render pass that
// opens gets it as its label, a pass already open marks the change with a debug group.
void MetalSetPassName(FMetalBackend* B,const char* Name);
// Writes the next frame as a GPU trace Xcode opens, to Path ending in .gputrace. Error receives why not.
// Metal only writes them when the game was started with MTL_CAPTURE_ENABLED=1 in its environment.
bool MetalCaptureFrame(FMetalBackend* B,const char* Path,char* Error,int ErrorSize);

// Keeps a copy of the next frame's drawable, which MetalEndFrame waits for.
void MetalRequestCapture(FMetalBackend* B);
// The copy, BGRA rows top down, false when there is none.
bool MetalTakeCapture(FMetalBackend* B,int* Width,int* Height,const unsigned char** Pixels);

// Buffers live in memory the CPU and GPU share. One the GPU may still read must not be rewritten, use
// MetalTransient for data that changes every frame.
FMetalBuffer* MetalCreateBuffer(FMetalBackend* B,int Size);
void* MetalBufferContents(FMetalBuffer* Buffer);
void MetalReleaseBuffer(FMetalBuffer* Buffer);
// Room for Size bytes that only this frame uses. Buffer and Offset receive where it is.
void* MetalTransient(FMetalBackend* B,int Size,int Alignment,FMetalBuffer** Buffer,int* Offset);

enum EMetalPixelFormat
{
	MPF_BGRA8,
	MPF_BC1,
	MPF_BC2,
	MPF_BC3,
	// Only for targets.
	MPF_RGBA8,
	MPF_RG8,
	MPF_RG11B10F,
	MPF_RGB10A2,
	MPF_Depth,
	MPF_RG16F,	// Motion vectors.
	MPF_RGBA16F,
	// Uploaded from floats with MetalUploadFloats.
	MPF_R16F,
	MPF_R32F,
};

FMetalTexture* MetalCreateTexture(FMetalBackend* B,bool Cube,EMetalPixelFormat Format,int Width,int Height,int NumMips);
// A texture to draw into, which shaders can read when it has one sample.
FMetalTexture* MetalCreateTarget(FMetalBackend* B,EMetalPixelFormat Format,int Width,int Height,int Samples);

// Where draws and clears go. Multisampled textures are resolved into Resolve and DepthResolve whenever
// a pass into them ends.
struct FMetalTarget
{
	int				NumColors;
	FMetalTexture*	Color[METAL_MAX_COLOR_TARGETS];
	FMetalTexture*	Resolve[METAL_MAX_COLOR_TARGETS];
	FMetalTexture*	Depth;
	FMetalTexture*	DepthResolve;
};
// NULL is the drawable, with a depth texture of its size.
void MetalSetTarget(FMetalBackend* B,const FMetalTarget* Target);
// Writes a mip of a face, 0 to 5 for a cube. Pitch is the bytes per row, or per row of blocks.
void MetalUploadTexture(FMetalTexture* Texture,int Face,int Mip,int X,int Y,int Width,int Height,const void* Data,int Pitch);
// Writes floats into a one channel float texture, converting them for MPF_R16F.
void MetalUploadFloats(FMetalTexture* Texture,int X,int Y,int Width,int Height,const float* Data);
void MetalReleaseTexture(FMetalTexture* Texture);

// Where the translated shaders and the binary archive of pipeline states are kept between runs.
// Opens the archive a former run left there.
void MetalSetCacheDirectory(FMetalBackend* B,const char* Directory);
// Writes the pipeline states that are new since the archive was opened or saved.
void MetalSaveCache(FMetalBackend* B);

// Translates the GLSL pair as MetalTranslateShaders does and compiles it, on a background thread. The
// translation is read from CacheFile when a former run wrote it there, and written there otherwise.
FMetalProgram* MetalStartProgram(FMetalBackend* B,const char* VertexGLSL,const char* FragmentGLSL,const char* const* Attributes,int NumAttributes,unsigned FragmentOutputs,bool FlipY,const char* CacheFile);
// 1 once the program can draw, 0 while it is built, -1 when that failed. Wait blocks until it is known.
int MetalProgramReady(FMetalProgram* Program,bool Wait);
// What the translation found, once the program is ready. The sources are gone by then.
const FMetalShaderResult* MetalProgramLayout(FMetalProgram* Program);
const char* MetalProgramError(FMetalProgram* Program);
// May be called while the program is still built.
void MetalReleaseProgram(FMetalProgram* Program);
// What the program's pipeline states are called in GPU captures and traces.
void MetalSetProgramLabel(FMetalProgram* Program,const char* Label);

enum EMetalVertexFormat
{
	MVF_None,
	MVF_Float1,
	MVF_Float2,
	MVF_Float3,
	MVF_Float4,
	MVF_Color,		// Four bytes as BGRA, read as normalized floats in that order.
};

struct FMetalVertexAttribute
{
	unsigned char	Format,		// EMetalVertexFormat, MVF_None for an attribute no stream has.
					Stream;
	unsigned short	Offset;
};

struct FMetalStream
{
	FMetalBuffer*	Buffer;
	int				Offset,
					Stride;
	bool			PerInstance;
};

enum EMetalPrimitive { MP_Triangles, MP_TriangleStrip, MP_Lines, MP_Points };
enum EMetalChannel { MCH_Red = 1, MCH_Green = 2, MCH_Blue = 4, MCH_Alpha = 8, MCH_All = 15 };
enum EMetalCull { MC_None, MC_Front, MC_Back };

struct FMetalDraw
{
	FMetalProgram*			Program;

	// Attribute N feeds the shader's attribute N, see MetalShader.h. What no stream has reads Default.
	FMetalVertexAttribute	Attributes[METAL_MAX_ATTRIBUTES];
	float					Defaults[METAL_MAX_ATTRIBUTES][4];
	int						NumStreams;
	FMetalStream			Streams[METAL_MAX_STREAMS];

	int						Primitive;		// EMetalPrimitive.
	int						Count,			// Vertices, or indices with an index buffer.
							First,			// The first vertex without an index buffer.
							Instances;		// 0 for a plain draw.
	FMetalBuffer*			Indices;		// NULL for a draw without.
	int						IndexOffset,	// Bytes.
							IndexSize,		// 2 or 4.
							BaseVertex;

	// Bound as buffer 0 and 1 of both stages.
	const void*				Uniforms;
	int						UniformSize;
	const void*				Scene;
	int						SceneSize;

	int						NumTextures;
	FMetalTexture*			Textures[METAL_MAX_TEXTURES];
	unsigned char			SamplerFlags[METAL_MAX_TEXTURES];	// EGLSLSamplerFlags bits.

	bool					Blend,
							SeparateAlpha;	// Alpha blends with SrcAlphaBlend and DstAlphaBlend, otherwise like the colour.
	unsigned char			MaskOff[METAL_MAX_COLOR_TARGETS];	// Channels of each target left alone, see EMetalChannel.
	unsigned char			SrcBlend,		// In EGLSLBlend's order.
							DstBlend,
							SrcAlphaBlend,
							DstAlphaBlend;
	bool					DepthTest,		// Less or equal, otherwise always.
							DepthWrite;
	int						Cull;			// EMetalCull, front faces wind counterclockwise as in GL.
	float					DepthBias,		// In units of the smallest depth step, like glPolygonOffset's.
							DepthSlope;
	// In the target's pixels from the top left, and the depth range.
	int						Viewport[4];
	float					DepthNear,
							DepthFar;
};

void MetalDraw(FMetalBackend* B,const FMetalDraw* Draw);

// Whether MetalFX's spatial scaler runs on this GPU.
bool MetalSupportsUpscaling(FMetalBackend* B);
// Scales Input, a gamma encoded colour, up to Width by Height with MetalFX. Returns the result, which the
// backend owns and keeps until the next call with another size.
FMetalTexture* MetalUpscale(FMetalBackend* B,FMetalTexture* Input,int Width,int Height);
// MetalFX's temporal scaler, which antialiases as it scales, also at the same size. Depth is the input's,
// Motion holds where each pixel was in the frame before, in its pixels, as MPF_RG16F. The input was drawn
// shifted by Jitter pixels, in [-0.5,0.5], within each pixel. Reset drops the history, after a cut.
bool MetalSupportsTemporalUpscaling(FMetalBackend* B);
FMetalTexture* MetalUpscaleTemporal(FMetalBackend* B,FMetalTexture* Input,FMetalTexture* Depth,FMetalTexture* Motion,int Width,int Height,float JitterX,float JitterY,bool Reset);

#endif
