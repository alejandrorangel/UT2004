// The material compiler the GLSL render devices share. It turns a material into one GLSL ES 3.0
// fragment program and the state to draw it with, see GLSLMaterial.cpp. OpenGLDrv compiles the GLSL
// as it is, MetalDrv translates it to MSL. Each device caches the programs and binds the state itself.

#ifndef HEADER_GLSLMATERIAL
#define HEADER_GLSLMATERIAL

#include "Engine.h"

enum
{
	GLSL_MAX_TEXTURES	= 16,
	GLSL_MAX_MATRICES	= 8,
	GLSL_MAX_CONSTANTS	= 8,
	GLSL_MAX_LIGHTS		= 8,
};

// The first person weapon is drawn into the front of the depth range.
#define VIEW_MODEL_DEPTH 0.015625

// Defines, so the volumetric fog shader can be built from them.
#define FOG_LIGHTS		32
#define FOG_TILE		32	// Octahedral distance map of a light, in texels.
#define FOG_ATLAS_TILES	16	// Tiles across the atlas.
#define FOG_SUN_SIZE	64
#define HEAT_BLASTS 4

// The share of the distance fog at X from its start to its end. It builds up exponentially like real
// fog and ramps in after the start so there is no visible edge, yet still covers everything at the
// end, where the level is culled. FogAt is the share at camera space P, for the scene block's Fog.
// Volumetric fog is thinner upward and thicker downward.
#define GLSL_FOG_AMOUNT \
	"float FogAmount(float X, float Density)\n" \
	"{\n" \
	"	float Depth = X < 0.3 ? 5.0 * X * X : 3.0 * X - 0.45;\n" \
	"	return (1.0 - exp(-Density * Depth)) / (1.0 - exp(-Density * 2.55));\n" \
	"}\n" \
	"float FogAt(vec3 P, vec3 Up, vec4 Fog)\n" \
	"{\n" \
	"	if (Fog.z < 0.5)\n" \
	"		return 0.0;\n" \
	"	float Dist = length(P);\n" \
	"	float X = clamp((Dist - Fog.x) / (Fog.y - Fog.x), 0.0, 1.0);\n" \
	"	return Fog.w > 0.5 ? FogAmount(X, exp2(-1.5 * dot(P, Up) / max(Dist, 1.0))) : X;\n" \
	"}\n"

// The framebuffer blend factors a material asks for, as in D3D.
enum EGLSLBlend
{
	GB_Zero,
	GB_One,
	GB_SrcColor,
	GB_OneMinusSrcColor,
	GB_SrcAlpha,
	GB_OneMinusSrcAlpha,
	GB_DstColor,
};

enum EGLSLSamplerFlags
{
	GSF_ClampU		= 1,
	GSF_ClampV		= 2,
	GSF_Mipmapped	= 4,
	GSF_Nearest		= 8,	// Depth textures are incomplete with linear filtering.
	GSF_Isotropic	= 16,	// Anisotropic taps reach the filler around an atlas rectangle.
};

enum EGLSLHeat { HEAT_None, HEAT_Hot, HEAT_Lava };

// A texture as the device cached it. Whether it is a cubemap is the device's call, it may turn a
// cubemap it cannot use into a plain texture.
class FGLSLTexture
{
public:
	virtual UBOOL IsCubemap() const = 0;
protected:
	~FGLSLTexture() {}
};

// What a material draws with besides its program.
struct FGLSLMaterialState
{
	INT				NumTextures,
					NumMatrices,
					NumConstants;
	FGLSLTexture*	Textures[GLSL_MAX_TEXTURES];
	BYTE			SamplerFlags[GLSL_MAX_TEXTURES];
	FMatrix			Matrices[GLSL_MAX_MATRICES];
	FPlane			Constants[GLSL_MAX_CONSTANTS];
	INT				GlobalColorConstant;	// The constant SetGlobalColor replaces, or INDEX_NONE.
	BYTE			SrcBlend,				// EGLSLBlend.
					DstBlend;
	UBOOL			AlphaTest;
	FLOAT			AlphaRef;
	UBOOL			ZWrite,
					ZTest,
					TwoSided,
					Beam,			// A fake light shaft, drawn after the rest of the level.
					Heat,			// Writes how hot it looks into the world's alpha, for the heat haze.
					DepthPass,		// Blended without depth, drawn again into depth where mostly opaque, so the post process fog sees it.
					Reflectivity;	// Blends its reflectivity into the reflection's alpha.

	void Reset();
};

// A dynamic light as the shaders take it.
struct FGLSLLight
{
	FPlane	Position;	// W is the radius.
	FPlane	Direction;
	FPlane	Color;
	FPlane	Params;		// X is the type, Y the spot cone sine.
};

// Layout of the std140 Scene block in the shaders.
struct FGLSLSceneBlock
{
	FMatrix	WorldToCamera,
			CameraToScreen;
	FPlane	ClipAdjust,
			Fog,
			FogColor,
			Ambient,
			Options,		// X dynamic lights, Y static lighting, Z 2x lighting, W the frame's seed of the foliage fade noise.
			FogUp;			// World up in camera space, for the volumetric fog's height. W is 1 in the world framebuffer.
	FPlane	LightPosition[GLSL_MAX_LIGHTS],
			LightDirection[GLSL_MAX_LIGHTS],
			LightColor[GLSL_MAX_LIGHTS],
			LightParams[GLSL_MAX_LIGHTS];
	FMatrix	PrevWorldToScreen;	// The view the frame before, for the motion a temporal upscaler reads.
};

// The light as SampleIntensity in the shaders lights with it, for SetLight.
FGLSLLight GLSLLight(FDynamicLight* Light,FLOAT Scale,const FSphere& LitSphere);

// What the post processing and the env maps find out about the player's view, kept across frames.
// The devices fill WorldLights from SetLight while the world draws and empty it when it ends.
class FGLSLView
{
public:
	TArray<FDynamicLight*>	WorldLights;	// The lights actors in the world were lit by.
	AActor*					ShadowLight;	// Only compared, never dereferenced, the actor may be gone.
	FLOAT					FocusDiopters;
	DOUBLE					FocusTime;

	// A world env map's capture point and the box its surroundings are projected on, the Probe uniform.
	struct FProbe
	{
		FVector	Origin,
				Min,
				Max;
	};
	TMap<QWORD,FProbe>		Probes;			// By quantised origin, so objects that stay put trace once.
	TMap<QWORD,FProbe>		CoarseProbes;	// The first box traced in each larger cell, shared with what moves through it.
	FName					ProbeMap;

	// Explosions seen lately. Actors carry no spawn time, so the first frame one shows up starts its blast wave.
	struct FBlast
	{
		AActor*	Actor;		// Only compared, NULL once the actor is gone.
		FVector	Location;
		FLOAT	Radius,
				Start;
	};
	FBlast					Blasts[16];
	TMap<FName,FLOAT>		BlastRadii;		// By actor class name, the matching is too slow for every frame.

	FGLSLView();
	// The light the contact shadows fall from, in camera space: a direction with W 0 for the sun,
	// a position with its radius in W otherwise, all zero for none.
	FPlane PickShadowLight(UViewport* Viewport,const FMatrix& ViewWorldToCamera);
	// The blast waves of the heat haze, HEAT_BLASTS positions and ages then as many radii.
	void PickBlasts(UViewport* Viewport,const FMatrix& ViewWorldToCamera,FPlane* Out);
	// The distance the depth of field focuses at, eased toward what the view points at.
	FLOAT PickFocus(UViewport* Viewport,const FMatrix& ViewWorldToCamera);
	FProbe FindProbe(UViewport* Viewport,const FMatrix& LocalToWorld,UBOOL ViewModel);
};

// What the volumetric fog pass needs from the CPU. Positions and directions are in camera space.
struct FGLSLFogLights
{
	INT		NumLights;
	FPlane	Position[FOG_LIGHTS],	// W is the radius.
			Color[FOG_LIGHTS],		// W is the atlas tile, -1 for none.
			Spot[FOG_LIGHTS],		// W is the cone sine, -1 for a point light.
			Sun,					// Toward the sun, W 1 if there is one.
			SunColor,
			SunU,					// The sun map's axes in texels and the boundary axis in units, W their value at the camera.
			SunV,
			SunAxis,
			Fog;					// Start, end, enabled and the scattering density.
};

// The device's side of the fog's shadows. It keeps the Atlas, FOG_ATLAS_TILES * FOG_TILE square, which
// starts out at 1, and the SunMap, FOG_SUN_SIZE square at full float precision.
class FGLSLFogHost
{
public:
	// Calls FGLSLFog::Flush, and drops what else belongs to the level, like the post processing's history.
	virtual void FlushShadows() = 0;
	virtual void UploadShadowRow(INT X,INT Y,const FLOAT* Row) = 0;	// FOG_TILE texels of the atlas.
	virtual void UploadSunMap(const FLOAT* Texels) = 0;				// The whole sun map.
};

// The lights the volumetric fog scatters and their shadows, traced a little each frame. Static lights
// keep their atlas tile while they are among the recently used, the sun map follows the camera.
class FGLSLFog
{
public:
	struct FShadowTile
	{
		AActor*	Light;		// Only compared.
		FVector	Position;
		FLOAT	Radius;
		INT		Rows;		// Traced so far, the tile is used once all are.
		DOUBLE	Used;
	};
	FGLSLFogLights		FogLights;
	TMap<AActor*,FLOAT>	FogFades;
	DOUBLE				FogTime;
	FShadowTile			ShadowTiles[FOG_ATLAS_TILES * FOG_ATLAS_TILES];
	ULevel*				ShadowLevel;		// Only compared.
	FVector				SunDirection;
	INT					SunCells[FOG_SUN_SIZE * FOG_SUN_SIZE][2];
	UBOOL				SunPending[FOG_SUN_SIZE * FOG_SUN_SIZE];
	FLOAT				SunTexels[FOG_SUN_SIZE * FOG_SUN_SIZE];

	FGLSLFog();
	void Flush();
	// The sun and the FOG_LIGHTS lights that matter most to the view, and a little more of their shadows traced.
	const FGLSLFogLights* PickFogLights(FGLSLFogHost& Host,UViewport* Viewport,const FMatrix& ViewWorldToCamera,const FMatrix& ViewCameraToScreen,const FPlane& ViewFog);

private:
	FLOAT TraceSunCell(ULevel* Level,INT I,INT J,FLOAT CameraS);
	void TraceShadows(FGLSLFogHost& Host,ULevel* Level,const FVector& Camera);
};

// The device's render state the program depends on.
struct FGLSLMaterialInput
{
	UViewport*			Viewport;
	FMatrix				WorldToCamera;
	FGLSLTexture*		Lightmap;
	UBOOL				UseStaticLighting,
						UseDynamicLighting,
						LightingOnly,
						Instanced;		// The program pairs with the INSTANCED variant of GLSLVertexShader.
	TMap<FName,BYTE>*	HeatKinds;		// EGLSLHeat by material name, kept by the device. NULL without heat haze.
};

class FGLSLMaterialHost
{
public:
	virtual FGLSLTexture* CacheTexture(FBaseTexture* Texture) = 0;
};

// Walks Material into State and the program key, which holds the address of every code fragment the
// walk chose and so tells programs apart without formatting the GLSL. Key keeps its allocation between
// calls. Returns the length of the key, 0 when the material cannot be compiled.
INT GLSLCompileMaterial(FGLSLMaterialHost& Host,const FGLSLMaterialInput& Input,UMaterial* Material,FGLSLMaterialState& State,TArray<BYTE>& Key,FString* ErrorString,UMaterial** ErrorMaterial);

// The fragment shader of a material whose key was new. Walks it again into State.
FString GLSLFragmentSource(FGLSLMaterialHost& Host,const FGLSLMaterialInput& Input,UMaterial* Material,FGLSLMaterialState& State);

// The vertex shader every material program pairs with, behind a header with the version line and
// INSTANCED for the variant DrawInstanced uses. Its attributes are, in order, aPosition, aNormal,
// aDiffuse, aSpecular, aTexCoord0 to 7 and for instances aInstance0 to 3.
extern const ANSICHAR* GLSLVertexShader;
// What the fragment programs start with.
extern const ANSICHAR* GLSLFragmentPrologue;

// The post processing, see GLSLPostProcess.cpp. The samplers are named for what a device binds to them:
// Frame, Occlusion, Depth, Reflection, Scattering, Indirect and Albedo, the history of an accumulation
// as History, and for the volumetric fog the shadow Atlas and the SunMap.
extern const ANSICHAR* GLSLFullscreenVertexShader;
extern const ANSICHAR* GLSLCopyFragmentShader;
extern const ANSICHAR* GLSLOverlayFragmentShader;
extern const ANSICHAR* GLSLOcclusionFragmentShader;
extern const ANSICHAR* GLSLIndirectFragmentShader;
extern const ANSICHAR* GLSLCompositeFragmentShader;
extern const ANSICHAR* GLSLDepthOfFieldFragmentShader;
extern const ANSICHAR* GLSLVolumetricFragmentShader;
extern const ANSICHAR* GLSLResolveFragmentShader;
extern const ANSICHAR* GLSLMotionFragmentShader;
extern const ANSICHAR* GLSLOcclusionResolveFragmentShader;

#endif
