// A render device on Metal for macOS, beside OpenGLDrv, picked with
// RenderDevice=MetalDrv.MetalRenderDevice under [Engine.Engine].
//
// The materials come from GLSLMaterial like OpenGLDrv's, and MetalShader translates their programs to MSL.
// The rest follows OpenGLDrv, so each part ports against the one it mirrors:
//   MetalRenderDevice.cpp     OpenGLRenderDevice.cpp     lifetime, frames, resource cache, caps
//   MetalRenderInterface.cpp  OpenGLRenderInterface.cpp  the FRenderInterface state and draws
//   MetalMaterial.cpp         OpenGLMaterial.cpp         the program cache
//   MetalResource.cpp         OpenGLResource.cpp         textures and buffers
//   MetalBackend.mm           (the GL calls)             everything that touches Metal
// The world draws into a target of its own, scaled and multisampled like OpenGLDrv's, which the composite
// of GLSLPostProcess.cpp puts into the drawable. The post processing's GLSL works out positions as if rows
// ran bottom up like GL's, so the world, the overlay and the passes between them are stored that way:
// drawn flipped, while Metal stores the drawable and render targets top down. The HUD and menus draw into the drawable after it.
// Labels the level draws over itself go to an overlay that is laid over the post processed world, and
// the fake light shafts wait until the level is done, as in OpenGLDrv.

#ifndef HEADER_METALDRV
#define HEADER_METALDRV

// Before Engine.h, which switches to 4-byte packing.
#pragma pack(push,8)
#include <SDL3/SDL.h>
#pragma pack(pop)
#include "MetalBackend.h"

#include "GLSLMaterial.h"

class UMetalRenderDevice;

enum
{
	MTL_MAX_STREAMS		= 8,
	MTL_MAX_QUADS		= 5461,
	MTL_MAX_STATE_DEPTH	= 128,
};

// The shader inputs in GLSLVertexShader's order, attribute N of MetalShader.h.
enum EMetalAttribute
{
	MA_Position,
	MA_Normal,
	MA_Diffuse,
	MA_Specular,
	MA_TexCoord0,
	MA_Instance0 = MA_TexCoord0 + 8,
	MA_Max = MA_Instance0 + 4
};

class FMetalResource
{
public:
	UMetalRenderDevice*	RenDev;
	QWORD				CacheId;
	INT					CachedRevision;

	FMetalResource(UMetalRenderDevice* InRenDev,QWORD InCacheId);
	virtual ~FMetalResource();
};

class FMetalTextureResource : public FMetalResource, public FGLSLTexture
{
public:
	FMetalTexture*	Texture;
	FMetalTexture*	Depth;			// Render targets have one.
	UBOOL			Cube;
	INT				Format,		// EMetalPixelFormat.
					Width,
					Height,
					NumMips;
	TArray<INT>		ChildRevisions;

	FMetalTextureResource(UMetalRenderDevice* InRenDev,QWORD InCacheId);
	virtual ~FMetalTextureResource();

	void Cache(FBaseTexture* Source);
	virtual UBOOL IsCubemap() const { return Cube; }

private:
	void Allocate(UBOOL InCube,INT InFormat,INT InWidth,INT InHeight,INT InNumMips);
	void Upload(INT Face,INT Level,FTexture* Source,INT SourceMip,ETextureFormat Format,INT MipWidth,INT MipHeight);
};

class FMetalVertexStream : public FMetalResource
{
public:
	FMetalBuffer*	Buffer;
	INT				Size;
	// Streams that change from one frame to the next, as skinned meshes do, are written to the frame's
	// ring instead of a buffer of their own per change.
	FMetalBuffer*	TransientBuffer;
	INT				TransientOffset;
	DWORD			TransientFrame,
					ChangedFrame;
	UBOOL			Transient;

	FMetalVertexStream(UMetalRenderDevice* InRenDev,QWORD InCacheId);
	virtual ~FMetalVertexStream();
	void Cache(FVertexStream* Source);
};

class FMetalIndexBuffer : public FMetalResource
{
public:
	FMetalBuffer*	Buffer;
	INT				Size;

	FMetalIndexBuffer(UMetalRenderDevice* InRenDev,QWORD InCacheId);
	virtual ~FMetalIndexBuffer();
	void Cache(FIndexBuffer* Source);
};

// The loose uniforms a program has, as offsets into its uniform buffer, INDEX_NONE where it has none.
enum EMetalUniform
{
	MU_LocalToWorld,
	MU_NormalToWorld,
	MU_WorldToLightmap,
	MU_InstanceRange,
	MU_Wind,
	MU_AlphaRef,
	MU_Probe,
	MU_SampleCount,
	MU_PrevLocalToWorld,
	MU_Matrix0,
	MU_Constant0 = MU_Matrix0 + GLSL_MAX_MATRICES,
	MU_Max = MU_Constant0 + GLSL_MAX_CONSTANTS
};

struct FMetalProgramEntry
{
	TArray<BYTE>		Key;
	FMetalProgramEntry*	NextSameHash;
	FMetalProgram*		Program;		// Built in the background, its draws are skipped until it is ready.
	UBOOL				LayoutRead;		// Uniforms holds the offsets the translation gave.
	INT					UniformSize,
						Uniforms[MU_Max];
};

struct FMetalMaterialState : public FGLSLMaterialState
{
	FMetalProgramEntry*	Program;

	void Reset();
};

struct FMetalStreamState
{
	FMetalBuffer*		Buffer;
	INT					Offset,
						Stride,
						NumComponents;
	FVertexComponent	Components[MAX_VERTEX_COMPONENTS];
};

class FMetalRenderInterface : public FRenderInterface, public FGLSLMaterialHost
{
public:
	struct FSavedState
	{
		INT					ViewportX,
							ViewportY,
							ViewportWidth,
							ViewportHeight;
		INT					ZBias;
		FMatrix				LocalToWorld,
							WorldToCamera,
							CameraToScreen;

		FMetalStreamState	Streams[MTL_MAX_STREAMS];
		INT					NumStreams;
		FVertexStream*		Source;			// What Streams[0] was cached from, NULL for dynamic vertices. Only valid until the draw.
		FMetalStreamState	Instances;
		UBOOL				Instanced;
		FMatrix				WorldToLightmap;
		FPlane				InstanceRange,
							InstanceWind;
		FMetalBuffer*		IndexBuffer;
		INT					IndexOffset,		// Bytes into IndexBuffer where index 0 is.
							IndexSize,
							IndexBufferBase;

		ECullMode			CullMode;
		UBOOL				UseDynamicLighting,
							UseStaticLighting,
							LightingModulate2X,
							LightingOnly;
		FMetalTextureResource*	Lightmap;
		FSphere				LitSphere;
		FColor				AmbientLightColor;
		FGLSLLight			Lights[GLSL_MAX_LIGHTS];
		UBOOL				LightEnabled[GLSL_MAX_LIGHTS];

		UBOOL				FogEnabled;
		FLOAT				FogStart,
							FogEnd;
		FColor				FogColor;

		FMetalMaterialState	Material;
		FMetalTextureResource*	RenderTarget;	// NULL for the world or the drawable.
	};

	UMetalRenderDevice*	RenDev;
	UViewport*			Viewport;
	FSavedState			SavedStates[MTL_MAX_STATE_DEPTH];
	FSavedState*		CurrentState;
	INT					SavedStateIndex;
	EPrecacheMode		PrecacheMode;
	UBOOL				InWorld,
						ViewModel,		// Only the first person weapon is left of the world.
						WorldDrawn,		// The level reached the world target.
						OverlayUsed;	// 2D drawn within the world went to the overlay this frame.
	FVector				FogUp;
	FMatrix				ViewWorldToCamera,
						ViewCameraToScreen;
	FPlane				ViewFog,		// The player's zone fog, start, end, enabled and W 1 once recorded.
						ViewFogColor;
	FGLSLView			View;
	// Objects' transforms this frame and the last, by vertex stream and section, for the motion the temporal
	// scaler follows. A mesh several objects share keeps one per object, told apart by where they are.
	TMap<QWORD,TArray<FMatrix> >	Transforms,
									PrevTransforms;
	FMatrix				ProbeLocalToWorld;	// The last probe looked up, as an object's sections share it.
	FGLSLView::FProbe	LastProbe;
	UBOOL				ProbeValid;

	struct FDeferredDraw
	{
		FSavedState		State;
		EPrimitiveType	Type;
		INT				FirstIndex,
						NumPrimitives;
	};
	TArray<FDeferredDraw>	DeferredDraws;	// Light beams, drawn once the level is done. Dynamic indices stay valid for the frame.

	TArray<BYTE>		DynamicVertices;
	INT					DynamicStride,
						DynamicSize;
	DWORD				DynamicComponents;

	FMetalRenderInterface(UMetalRenderDevice* InRenDev);

	void Locked(UViewport* InViewport);
	void Unlocked();

	// FRenderInterface interface.
	virtual void PushState();
	virtual void PopState();
	virtual UBOOL SetRenderTarget(FRenderTarget* RenderTarget);
	virtual void SetViewport(INT X,INT Y,INT Width,INT Height);
	virtual void Clear(UBOOL UseColor,FColor Color,UBOOL UseDepth,FLOAT Depth,UBOOL UseStencil,DWORD Stencil);
	virtual void BeginWorld();
	virtual void BeginViewModel(const FMatrix& WorldToCamera,const FMatrix& CameraToScreen);
	void EndWorld();
	virtual void PushHit(const BYTE* Data,INT Count) {}
	virtual void PopHit(INT Count,UBOOL Force) {}
	virtual void SetCullMode(ECullMode CullMode);
	virtual void SetAmbientLight(FColor Color);
	virtual void EnableLighting(UBOOL UseDynamic,UBOOL UseStatic,UBOOL Modulate2X,FBaseTexture* Lightmap,UBOOL LightingOnly,FSphere LitSphere);
	virtual void SetLight(INT LightIndex,FDynamicLight* Light,FLOAT Scale);
	virtual void SetNPatchTesselation(FLOAT Tesselation) {}
	virtual void SetDistanceFog(UBOOL Enable,FLOAT FogStart,FLOAT FogEnd,FColor Color);
	virtual void SetGlobalColor(FColor Color);
	virtual void SetTransform(ETransformType Type,const FMatrix& Matrix);
	virtual void SetMaterial(UMaterial* Material,FString* ErrorString,UMaterial** ErrorMaterial,INT* NumPasses);
	// Retail renders without stencil, see OpenGLDrv.
	virtual void SetStencilOp(ECompareFunction Test,DWORD Ref,DWORD Mask,EStencilOp FailOp,EStencilOp ZFailOp,EStencilOp PassOp,DWORD WriteMask) {}
	virtual void SetPrecacheMode(EPrecacheMode InPrecacheMode) { PrecacheMode = InPrecacheMode; }
	virtual void SetZBias(INT ZBias);
	virtual INT SetVertexStreams(EVertexShader Shader,FVertexStream** Streams,INT NumStreams);
	virtual INT SetDynamicStream(EVertexShader Shader,FVertexStream* Stream);
	virtual INT SetIndexBuffer(FIndexBuffer* IndexBuffer,INT BaseVertexIndex);
	virtual INT SetDynamicIndexBuffer(FIndexBuffer* IndexBuffer,INT BaseVertexIndex);
	virtual void DrawPrimitive(EPrimitiveType PrimitiveType,INT FirstIndex,INT NumPrimitives,INT MinIndex,INT MaxIndex);
	virtual UBOOL SetInstanceStream(FVertexStream* Instances,const FMatrix* WorldToLightmap,const FPlane* Range,const FPlane* Wind);
	virtual void DrawInstanced(EPrimitiveType PrimitiveType,INT FirstIndex,INT NumPrimitives,INT NumInstances);
	virtual int LockDynBuffer(BYTE** OutBuffer,int NumVerts,int Stride,DWORD ComponentFlags);
	virtual int UnlockDynBuffer();
	virtual void DrawDynQuads(INT NumPrimitives);
	virtual void DrawQuads(INT FirstVertex,INT NumPrimitives);

	// FGLSLMaterialHost interface.
	virtual FMetalTextureResource* CacheTexture(FBaseTexture* Texture);

	// Points draws and clears at the state's target and gives its rect in that target's pixels. Returns
	// whether the target is stored bottom up, which flips what is drawn into it.
	UBOOL CommitTarget(FSavedState* S,INT* Rect,UBOOL ToOverlay = 0);
	void DrawDeferred();

private:
	void Draw(EPrimitiveType PrimitiveType,INT FirstIndex,INT NumPrimitives,INT NumInstances);
	INT UseDynamicVertices(FMetalBuffer* Buffer,INT Offset,INT Stride,const FVertexComponent* Components,INT NumComponents);
	UBOOL CompileMaterial(UMaterial* Material,FString* ErrorString,UMaterial** ErrorMaterial);
};

// A post processing program and what its translation named, see GLSLPostProcess.cpp.
struct FMetalPostProgram
{
	const ANSICHAR*	Name;		// The pass, in GPU captures and traces.
	FMetalProgram*	Program;	// Writes bottom up, for the textures between the passes.
	FMetalProgram*	Direct;		// Writes top down, for the passes that end in the drawable. NULL for the others.
	TArray<BYTE>	Uniforms;	// The same layout in both.

	FMetalPostProgram() : Name(""), Program(NULL), Direct(NULL) {}
	// Copies Size bytes into the uniform called Name, when the program has one.
	void Set(const ANSICHAR* Name,const void* Data,INT Size);
	void Set(const ANSICHAR* Name,FLOAT Value) { Set(Name,&Value,sizeof(Value)); }
	void Set(const ANSICHAR* Name,const FPlane& Value) { Set(Name,&Value.X,sizeof(FPlane)); }
	// The texture slot of the sampler called Name, INDEX_NONE without.
	INT Slot(const ANSICHAR* Name);
};

// A texture a post processing pass draws into, made again when its size or format changes.
struct FMetalPostTarget
{
	FMetalTexture*	Texture;
	INT				Width,
					Height,
					Format;

	FMetalPostTarget() : Texture(NULL), Width(0), Height(0), Format(0) {}
};

// What a fullscreen pass reads, by the sampler's name in GLSLPostProcess.cpp.
struct FMetalPostInput
{
	const ANSICHAR*	Name;
	FMetalTexture*	Texture;
};

// The world's target, at ResolutionScale of the drawable. With multisampling the drawing goes to separate
// textures that are resolved into Color and Depth.
enum EMetalExtraTarget { MET_Reflection, MET_Albedo, MET_Max };

struct FMetalWorld
{
	FMetalTexture	*Color,
					*Depth,
					*MultisampleColor,
					*MultisampleDepth,
					*Extra[MET_Max],			// What the env maps added and how reflective, and the colour before lighting.
					*MultisampleExtra[MET_Max],
					*Velocity,					// How far each surface moved on screen, for the temporal scaler. NULL without it.
					*MultisampleVelocity;
	INT				Width,
					Height,
					Samples;
};

class UMetalRenderDevice : public URenderDevice, public FGLSLFogHost
{
	DECLARE_CLASS(UMetalRenderDevice,URenderDevice,CLASS_Config,MetalDrv)

	UBOOL	UseVSync,
			ReduceMouseLag,
			Antialiasing,
			AmbientOcclusion,
			ContactShadows,
			ScreenSpaceReflections,
			GlobalIllumination,
			VolumetricFog,
			DepthOfField,
			HeatHaze,
			Upscaling,			// MetalFX scales a world smaller than the drawable, otherwise it is stretched.
			RenderThread,		// Metal's encoding runs on a thread of its own, beside the game's.
			TemporalUpscaling;	// MetalFX's temporal scaler takes the world to the drawable, antialiasing it over frames.
	INT		ResolutionScale;	// Percent of the drawable the world renders at.
	// Retail render devices have this setting and server packages read it.
	FLOAT	DefaultTexMipBias;

	FRenderCaps				RenderCaps;
	FMetalRenderInterface	RenderInterface;
	FMetalBackend*			Backend;
	UViewport*				LockedViewport;
	UBOOL					FrameBegun,
							SupportsBC,
							SupportsUpscaling,
							SupportsTemporalUpscaling,
							TemporalActive;	// This frame's world is jittered for the temporal scaler.
	FLOAT					JitterX,		// The world's shift this frame, in its pixels, stored bottom up.
							JitterY;
	INT						DrawableWidth,
							DrawableHeight;
	DWORD					FrameCount,
							CaptureFrame;	// The frame -metalcapture=N writes a GPU trace of, 0 for none.
	FString					GpuName,
							ShaderCacheDirectory;	// Absolute, empty without a cache.

	TMap<QWORD,FMetalResource*>			Resources;
	TMap<DWORD,FMetalProgramEntry*>		Programs;	// By key hash, chained through NextSameHash.
	TMap<FName,BYTE>					HeatKinds;
	FMetalBuffer*						QuadIndices;
	FMetalWorld							World;
	FMetalPostProgram					Composite,
										Occlusion,
										OcclusionResolve,
										Indirect,
										Resolve,
										Volumetric,
										DepthOfFieldPass,
										OverlayPass,
										CopyPass,
										MotionPass;
	FMetalPostTarget					OcclusionTarget,
										OcclusionHistory[2],	// Occlusion averaged over frames, alternating.
										IndirectTarget,			// Light bounced off nearby surfaces at half the world size.
										IndirectHistory[2],
										ScatteringTarget,		// Light scattered by the fog at half the world size.
										ScatterHistory[2],
										FocusTarget,			// The lit world with its signed circle of confusion in alpha.
										OverlayTarget,			// Labels drawn within the world, laid over it after the post processing.
										ScaledTarget,			// The post processed world at its own size, for MetalFX.
										MotionTarget;			// Where each pixel of the world was the frame before, for the temporal scaler.
	FGLSLFog							Fog;
	FMetalTexture						*ShadowAtlas,			// Distance maps of static lights, as fractions of their radius.
										*SunShadow;				// Where the sun's shadow begins along its axis, world anchored and wrapping.
	FMatrix								PrevWorldToCamera,
										PrevWorldToScreen;
	FPlane								PrevProj;
	UBOOL								PrevViewValid,
										FrameViewValid,
										OcclusionHistoryValid,
										IndirectHistoryValid,
										ScatterHistoryValid;

	UMetalRenderDevice();
	void StaticConstructor();

	// URenderDevice interface.
	virtual UBOOL Init();
	virtual UBOOL SetRes(UViewport* Viewport,INT NewX,INT NewY,UBOOL Fullscreen,INT ColorBytes=0,UBOOL bSaveSize=true);
	virtual void Exit(UViewport* Viewport);
	virtual void Flush(UViewport* Viewport);
	virtual void FlushResource(QWORD CacheId);
	virtual UBOOL ResourceCached(QWORD CacheId);
	virtual UBOOL Exec(const TCHAR* Cmd,FOutputDevice& Ar);
	virtual FRenderInterface* Lock(UViewport* Viewport,BYTE* HitData,INT* HitSize);
	virtual void Unlock(FRenderInterface* RI);
	virtual void Present(UViewport* Viewport);
	virtual void ReadPixels(UViewport* Viewport,FColor* Pixels,UBOOL Flipped);
	virtual void SetEmulationMode(EHardwareEmulationMode Mode) {}
	virtual FRenderCaps* GetRenderCaps();

	FMetalResource* GetCachedResource(QWORD CacheId);
	// A copy of the stream in which vertices at one position share the sum of their normals, for light beams.
	FMetalBuffer* SmoothStream(FVertexStream* Source);
	// Starts building the program of a material whose key was new.
	FMetalProgramEntry* BuildProgram(const TArray<BYTE>& Key,INT KeyNum,UBOOL Instanced,UBOOL Velocity,const FString& Fragment,UMaterial* Material);
	// Without Wait an unfinished program returns 0 and its draws are skipped.
	UBOOL ProgramReady(FMetalProgramEntry* Entry,UBOOL Wait);
	// With Direct the program also gets the variant that draws into the drawable.
	void StartPostProgram(FMetalPostProgram& Program,const ANSICHAR* Name,const ANSICHAR* Fragment,UBOOL Direct = 0);
	void CreateWorld(INT Width,INT Height,INT Samples,INT Extra,UBOOL Velocity);
	void DestroyWorld();
	// Puts the world into the drawable through the passes the settings and the view allow, see GLSLPostProcess.cpp.
	void PostProcess(UBOOL ViewValid,const FPlane& Light,FLOAT Gamma,FLOAT FocusDistance,const FGLSLFogLights* FogLights,const FPlane* Blasts);
	// FGLSLFogHost interface.
	virtual void FlushShadows();
	virtual void UploadShadowRow(INT X,INT Y,const FLOAT* Row);
	virtual void UploadSunMap(const FLOAT* Texels);
	// Makes the shadow textures on first use.
	const FGLSLFogLights* PickFogLights(UViewport* Viewport,const FMatrix& ViewWorldToCamera,const FMatrix& ViewCameraToScreen,const FPlane& ViewFog);
	// Covers Target, the drawable for NULL, with Program reading Inputs. Depth and the sun map are read nearest.
	// Over lays premultiplied alpha over what is there.
	void DrawFullscreen(FMetalPostProgram& Program,FMetalTexture* Target,INT Width,INT Height,const FMetalPostInput* Inputs,INT NumInputs,UBOOL Over = 0);
	void CreatePostTarget(FMetalPostTarget& Target,INT Width,INT Height,INT Format);
	void DestroyPostTargets();
	// Averages Input with the history of former frames, reprojected by the camera's move. Returns the result.
	FMetalTexture* Accumulate(FMetalPostProgram& Program,FMetalPostTarget& Input,FMetalPostTarget History[2],UBOOL& Valid,INT Format,const FPlane& Proj,const FMatrix& Reproject);
};

#define AUTO_INITIALIZE_REGISTRANTS_METALDRV UMetalRenderDevice::StaticClass();

#endif
