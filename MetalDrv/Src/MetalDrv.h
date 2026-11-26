// A render device on Metal for macOS, beside OpenGLDrv, picked with
// RenderDevice=MetalDrv.MetalRenderDevice under [Engine.Engine].
//
// It follows OpenGLDrv's structure, so each part ports against the one it mirrors:
//   MetalRenderDevice.cpp     OpenGLRenderDevice.cpp     lifetime, frames, resource cache, caps
//   MetalRenderInterface.cpp  OpenGLRenderInterface.cpp  the FRenderInterface state and draws
//   MetalBackend.mm           (the GL calls)             everything that touches Metal
// Still to come, in this order: vertex and index buffers with a per-frame ring like FOpenGLDynamicBuffer,
// textures (BC formats are native, so no squish fallback), the material programs, the world and scene
// render targets, then OpenGLPostProcess.cpp and OpenGLFog.cpp.
//
// The materials keep FOpenGLCompiler's walk and program key. Its GLSL becomes MSL either through
// glslang and SPIRV-Cross at program build time, the route MoltenVK takes, or by emitting MSL
// directly from the same fragments. The first gets every material at once, the second drops a dependency.

#ifndef HEADER_METALDRV
#define HEADER_METALDRV

// Before Engine.h, which switches to 4-byte packing.
#pragma pack(push,8)
#include <SDL3/SDL.h>
#pragma pack(pop)
#include "MetalBackend.h"

#include "Engine.h"

class UMetalRenderDevice;

enum { MTL_MAX_STATE_DEPTH = 128 };

class FMetalRenderInterface : public FRenderInterface
{
public:
	struct FSavedState
	{
		INT		ViewportX,
				ViewportY,
				ViewportWidth,
				ViewportHeight;
		INT		ZBias;
		ECullMode	CullMode;
		FMatrix	LocalToWorld,
				WorldToCamera,
				CameraToScreen;
	};

	UMetalRenderDevice*	RenDev;
	UViewport*			Viewport;
	FSavedState			SavedStates[MTL_MAX_STATE_DEPTH];
	FSavedState*		CurrentState;
	INT					SavedStateIndex;
	EPrecacheMode		PrecacheMode;
	// Room for LockDynBuffer until the dynamic ring exists.
	TArray<BYTE>		DynamicScratch;

	FMetalRenderInterface(UMetalRenderDevice* InRenDev);

	void Locked(UViewport* InViewport);
	void Unlocked();

	// FRenderInterface interface.
	virtual void PushState();
	virtual void PopState();
	virtual UBOOL SetRenderTarget(FRenderTarget* RenderTarget);
	virtual void SetViewport(INT X,INT Y,INT Width,INT Height);
	virtual void Clear(UBOOL UseColor,FColor Color,UBOOL UseDepth,FLOAT Depth,UBOOL UseStencil,DWORD Stencil);
	virtual void PushHit(const BYTE* Data,INT Count) {}
	virtual void PopHit(INT Count,UBOOL Force) {}
	virtual void SetCullMode(ECullMode CullMode);
	virtual void SetAmbientLight(FColor Color) {}
	virtual void EnableLighting(UBOOL UseDynamic,UBOOL UseStatic,UBOOL Modulate2X,FBaseTexture* Lightmap,UBOOL LightingOnly,FSphere LitSphere) {}
	virtual void SetLight(INT LightIndex,FDynamicLight* Light,FLOAT Scale) {}
	virtual void SetNPatchTesselation(FLOAT Tesselation) {}
	virtual void SetDistanceFog(UBOOL Enable,FLOAT FogStart,FLOAT FogEnd,FColor Color) {}
	virtual void SetGlobalColor(FColor Color) {}
	virtual void SetTransform(ETransformType Type,const FMatrix& Matrix);
	virtual void SetMaterial(UMaterial* Material,FString* ErrorString,UMaterial** ErrorMaterial,INT* NumPasses);
	// Retail renders without stencil, see OpenGLDrv.
	virtual void SetStencilOp(ECompareFunction Test,DWORD Ref,DWORD Mask,EStencilOp FailOp,EStencilOp ZFailOp,EStencilOp PassOp,DWORD WriteMask) {}
	virtual void SetPrecacheMode(EPrecacheMode InPrecacheMode) { PrecacheMode = InPrecacheMode; }
	virtual void SetZBias(INT ZBias);
	virtual INT SetVertexStreams(EVertexShader Shader,FVertexStream** Streams,INT NumStreams) { return 0; }
	virtual INT SetDynamicStream(EVertexShader Shader,FVertexStream* Stream) { return 0; }
	virtual INT SetIndexBuffer(FIndexBuffer* IndexBuffer,INT BaseVertexIndex) { return 0; }
	virtual INT SetDynamicIndexBuffer(FIndexBuffer* IndexBuffer,INT BaseVertexIndex) { return 0; }
	virtual void DrawPrimitive(EPrimitiveType PrimitiveType,INT FirstIndex,INT NumPrimitives,INT MinIndex,INT MaxIndex) {}
	virtual int LockDynBuffer(BYTE** OutBuffer,int NumVerts,int Stride,DWORD ComponentFlags);
	virtual int UnlockDynBuffer() { return 0; }
	virtual void DrawDynQuads(INT NumPrimitives) {}
	virtual void DrawQuads(INT FirstVertex,INT NumPrimitives) {}
};

class UMetalRenderDevice : public URenderDevice
{
	DECLARE_CLASS(UMetalRenderDevice,URenderDevice,CLASS_Config,MetalDrv)

	UBOOL	UseVSync,
			ReduceMouseLag;
	// Retail render devices have this setting and server packages read it.
	FLOAT	DefaultTexMipBias;

	FRenderCaps				RenderCaps;
	FMetalRenderInterface	RenderInterface;
	FMetalBackend*			Backend;
	UViewport*				LockedViewport;
	UBOOL					FrameBegun;
	FString					GpuName;

	UMetalRenderDevice();
	void StaticConstructor();

	// URenderDevice interface.
	virtual UBOOL Init();
	virtual UBOOL SetRes(UViewport* Viewport,INT NewX,INT NewY,UBOOL Fullscreen,INT ColorBytes=0,UBOOL bSaveSize=true);
	virtual void Exit(UViewport* Viewport);
	virtual void Flush(UViewport* Viewport);
	virtual void FlushResource(QWORD CacheId) {}
	virtual UBOOL ResourceCached(QWORD CacheId) { return 0; }
	virtual UBOOL Exec(const TCHAR* Cmd,FOutputDevice& Ar);
	virtual FRenderInterface* Lock(UViewport* Viewport,BYTE* HitData,INT* HitSize);
	virtual void Unlock(FRenderInterface* RI);
	virtual void Present(UViewport* Viewport);
	virtual void ReadPixels(UViewport* Viewport,FColor* Pixels,UBOOL Flipped);
	virtual void SetEmulationMode(EHardwareEmulationMode Mode) {}
	virtual FRenderCaps* GetRenderCaps();
};

#define AUTO_INITIALIZE_REGISTRANTS_METALDRV UMetalRenderDevice::StaticClass();

#endif
