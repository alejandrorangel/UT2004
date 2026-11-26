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
};

// Creates the device, the queue and the CAMetalLayer of the window, which needs SDL_WINDOW_METAL.
// Name receives the GPU's name. NULL when the window has no Metal view or the Mac has no Metal device.
FMetalBackend* MetalCreate(SDL_Window* Window,char* Name,int NameSize);
void MetalDestroy(FMetalBackend* B);
bool MetalSupportsBC(FMetalBackend* B);

// Without vsync the layer presents as soon as a frame is done. With LowLatency only one frame is in
// flight, the CPU waits for the GPU like OpenGLDrv's ReduceMouseLag fence, otherwise two are.
void MetalSetPresentMode(FMetalBackend* B,bool VSync,bool LowLatency);

// Waits for a free frame slot and takes the layer's next drawable at the window's pixel size, which
// Width and Height receive. False when there is none to draw into, like a minimised window.
bool MetalBeginFrame(FMetalBackend* B,int* Width,int* Height);
// Clears the parts asked for within Rect, in drawable pixels from the top left. A clear of the whole
// drawable before the pass's first draw is its load action, others are drawn.
void MetalClear(FMetalBackend* B,bool Color,float R,float G,float Bl,float A,bool Depth,float DepthValue,const int* Rect);
// Ends the open pass, presents the drawable and commits the frame.
void MetalEndFrame(FMetalBackend* B);
// Blocks until the GPU finished all committed work, before resources go away.
void MetalWaitIdle(FMetalBackend* B);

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
};

FMetalTexture* MetalCreateTexture(FMetalBackend* B,bool Cube,EMetalPixelFormat Format,int Width,int Height,int NumMips);
// Writes a mip of a face, 0 to 5 for a cube. Pitch is the bytes per row, or per row of blocks.
void MetalUploadTexture(FMetalTexture* Texture,int Face,int Mip,int X,int Y,int Width,int Height,const void* Data,int Pitch);
void MetalReleaseTexture(FMetalTexture* Texture);

// Compiles translated shaders. Error receives the log when it fails and the result is NULL.
FMetalProgram* MetalCreateProgram(FMetalBackend* B,const char* VertexMSL,const char* FragmentMSL,char* Error,int ErrorSize);
void MetalReleaseProgram(FMetalProgram* Program);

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

	bool					Blend;
	unsigned char			SrcBlend,		// In EGLSLBlend's order.
							DstBlend;
	bool					DepthTest,		// Less or equal, otherwise always.
							DepthWrite;
	int						Cull;			// EMetalCull, front faces wind counterclockwise as in GL.
	float					DepthBias,		// In units of the smallest depth step, like glPolygonOffset's.
							DepthSlope;
	// In drawable pixels from the top left, and the depth range.
	int						Viewport[4];
	float					DepthNear,
							DepthFar;
};

void MetalDraw(FMetalBackend* B,const FMetalDraw* Draw);

#endif
