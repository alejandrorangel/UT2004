// The fixed function drivers squeeze a material into a few texture stages and fall back to extra
// passes or simpler materials when it does not fit. Here every material becomes one generated
// program, so there are no stage limits, no fallbacks and a single pass. The equations follow
// D3D9Drv, the renderer the content was made for.

#include "GLSLMaterial.h"

struct FGLSLModifierInfo
{
	UBOOL	ModifyTextureTransforms,
			ModifyFramebufferBlending,
			ModifyColor,
			ModifyOpacity;

	FMatrix	Matrix;
	BYTE	TexCoordSource,
			TexCoordCount;
	UBOOL	TexCoordProjected;

	BYTE	FrameBufferBlending;
	UBOOL	ZWrite,
			ZTest,
			AlphaTest,
			TwoSided;
	BYTE	AlphaRef;

	FColor	Color;
	UBOOL	AlphaBlend;

	UMaterial*	Opacity;
	UBOOL		OpacityOverrideTexModifier;

	FGLSLModifierInfo()
	:	ModifyTextureTransforms(0), ModifyFramebufferBlending(0), ModifyColor(0), ModifyOpacity(0)
	,	Matrix(FMatrix::Identity), TexCoordSource(TCS_Stream0), TexCoordCount(TCN_2DCoords), TexCoordProjected(0)
	,	FrameBufferBlending(FB_Overwrite), ZWrite(1), ZTest(1), AlphaTest(0), TwoSided(0), AlphaRef(0)
	,	Color(0,0,0,0), AlphaBlend(0), Opacity(NULL), OpacityOverrideTexModifier(0)
	{}

	void SetSource(BYTE Source,const FMatrix& InMatrix,BYTE Count=TCN_2DCoords,UBOOL Projected=0)
	{
		ModifyTextureTransforms	= 1;
		TexCoordSource			= Source;
		Matrix					= InMatrix;
		TexCoordCount			= Count;
		TexCoordProjected		= Projected;
	}
};

// Stock materials that fake light shafts with translucent meshes. Nothing else marks them.
static const TCHAR* LightBeams[][2] =
{
	{ TEXT("Litespray_shade"),			TEXT("AWGlobal.Shaders.Litespray_shade") },
	{ TEXT("TowerLightConePanner"),		TEXT("TowerTerrain.General.TowerLightConePanner") },
	{ TEXT("TowerLightConeGradient"),	TEXT("TowerTerrain.General.TowerLightConeGradient") },
	{ TEXT("lightbeamendshader1"),		TEXT("HourAdaraTexor.lightbeamendshader1") },
	{ TEXT("SC_SpotLightGrad_S"),		TEXT("SC_Intro.SpotLights.SC_SpotLightGrad_S") },
	{ TEXT("streaker"),					TEXT("Egypt_tech_Epic.Shaders.streaker") },
	{ TEXT("LightBoxFB"),				TEXT("PC_UrbanTex.pauls_stuff.LightBoxFB") },
	{ TEXT("LightBox"),					TEXT("Bastien.Effects.LightBox") },
};

// Runs for every draw, so the path is only built when the name matches.
static UBOOL IsLightBeam(UMaterial* Material)
{
	for( INT i=0; i<ARRAY_COUNT(LightBeams); i++ )
		if( appStricmp(Material->GetName(),LightBeams[i][0]) == 0 && appStricmp(Material->GetPathName(),LightBeams[i][1]) == 0 )
			return 1;
	return 0;
}

// Uses the material type bits where set, because Cast<> is slow.
template<class T,DWORD Type> static T* MaterialCast(UMaterial* Material)
{
	if( !Material )
		return NULL;
	return (Material->MaterialType & Type) ? (T*)Material : Material->MaterialType == 0 ? Cast<T>(Material) : NULL;
}

// Fire, muzzle flashes, explosions and lava can only be told by what their art is called. A cold word
// in the name rules a material out, which keeps smoke, coronas and energy weapons still.
static const TCHAR* ColdNames[]	= { TEXT("SMOKE"), TEXT("STEAM"), TEXT("COOL"), TEXT("SHOCK"), TEXT("LINK"), TEXT("BIO"), TEXT("PLASMA"), TEXT("FLARE"), TEXT("CORONA") };
static const TCHAR* LavaNames[]	= { TEXT("LAVA"), TEXT("MAGMA"), TEXT("MOLTEN") };
static const TCHAR* HotNames[]	= { TEXT("FLAME"), TEXT("FIRE"), TEXT("BURN"), TEXT("NAPALM"), TEXT("EXPLO"), TEXT("EXP1_"), TEXT("EXP2_"), TEXT("EXP7_"), TEXT("WE1_"), TEXT("BLAST"), TEXT("MUZZLE"), TEXT("FLASH"), TEXT("EXHAUST") };

static UBOOL HasName(const FString& Name,const TCHAR** Names,INT Count)
{
	for( INT i=0; i<Count; i++ )
		if( appStrstr(*Name,Names[i]) )
			return 1;
	return 0;
}

static INT HeatKind(TMap<FName,BYTE>& HeatKinds,UMaterial* Material)
{
	// Particles and xEmitters pass one wrapper for every texture, so only what it wraps can be remembered.
	for( INT i=0; i<8 && Material; i++ )
	{
		if( UModifier* Modifier = MaterialCast<UModifier,MT_Modifier>(Material) )
			Material = Modifier->Material;
		else if( UParticleMaterial* Particle = MaterialCast<UParticleMaterial,MT_ParticleMaterial>(Material) )
			Material = Particle->BitmapMaterial;
		else
			break;
	}
	if( !Material )
		return HEAT_None;
	if( BYTE* Known = HeatKinds.Find(Material->GetFName()) )
		return *Known;
	// Only its own name, a group called Lava also holds the rock around it.
	FString	Name = FString(Material->GetName()).Caps();
	BYTE	Kind = HasName(Name,ColdNames,ARRAY_COUNT(ColdNames)) ? HEAT_None
				: HasName(Name,LavaNames,ARRAY_COUNT(LavaNames)) ? HEAT_Lava
				: HasName(Name,HotNames,ARRAY_COUNT(HotNames)) ? HEAT_Hot : HEAT_None;
	HeatKinds.Set(Material->GetFName(),Kind);
	return Kind;
}

// Strips the modifiers off a chain ending in a T and folds them into Info.
template<class T,DWORD Type> static T* CheckMaterial(FLOAT Time,UMaterial* InMaterial,FGLSLModifierInfo* Info=NULL)
{
	T* Material = MaterialCast<T,Type>(InMaterial);
	if( Material )
		return Material;

	UModifier* Modifier = MaterialCast<UModifier,MT_Modifier>(InMaterial);
	while( Modifier )
	{
		Material = MaterialCast<T,Type>(Modifier->Material);
		Modifier = MaterialCast<UModifier,MT_Modifier>(Modifier->Material);
	}

	if( Material && Info )
	{
		UBOOL NeedSource = 1;
		for( Modifier = MaterialCast<UModifier,MT_Modifier>(InMaterial); Modifier; Modifier = MaterialCast<UModifier,MT_Modifier>(Modifier->Material) )
		{
			if( UTexModifier* TexModifier = MaterialCast<UTexModifier,MT_TexModifier>(Modifier) )
			{
				// GetMatrix comes first, UTexEnvMap sets its source in it.
				if( FMatrix* TexMatrix = TexModifier->GetMatrix(Time) )
				{
					Info->ModifyTextureTransforms = 1;
					Info->Matrix *= *TexMatrix;
				}
				if( NeedSource && TexModifier->TexCoordSource != TCS_NoChange )
				{
					Info->ModifyTextureTransforms	= 1;
					Info->TexCoordSource			= TexModifier->TexCoordSource;
					Info->TexCoordCount				= TexModifier->TexCoordCount;
					Info->TexCoordProjected			= TexModifier->TexCoordProjected;
					NeedSource = 0;
				}
			}
			if( UFinalBlend* FinalBlend = MaterialCast<UFinalBlend,MT_FinalBlend>(Modifier) )
			{
				Info->ModifyFramebufferBlending	= 1;
				Info->FrameBufferBlending		= FinalBlend->FrameBufferBlending;
				Info->ZWrite					= FinalBlend->ZWrite;
				Info->ZTest						= FinalBlend->ZTest;
				Info->AlphaTest					= FinalBlend->AlphaTest;
				Info->TwoSided					= FinalBlend->TwoSided;
				Info->AlphaRef					= FinalBlend->AlphaRef;
			}
			if( UColorModifier* ColorModifier = MaterialCast<UColorModifier,MT_ColorModifier>(Modifier) )
			{
				Info->ModifyColor	= 1;
				Info->AlphaBlend	|= ColorModifier->AlphaBlend;
				Info->TwoSided		|= ColorModifier->RenderTwoSided;
				Info->Color			= ColorModifier->Color;
			}
			if( UOpacityModifier* OpacityModifier = MaterialCast<UOpacityModifier,MT_OpacityModifier>(Modifier) )
			{
				Info->ModifyOpacity					= 1;
				Info->Opacity						= OpacityModifier->Opacity;
				Info->OpacityOverrideTexModifier	= OpacityModifier->bOverrideTexModifier;
			}
		}
	}
	return Material;
}

// Walks a material once per SetMaterial to fill the material state and build the
// program key. The key holds the address of every code fragment emitted, plus the
// few choices that change code outside them, so the GLSL text itself is only
// formatted when a program has to be built.
class FGLSLMaterialCompiler
{
public:
	FGLSLMaterialHost&					Host;
	const FGLSLMaterialInput&			S;
	FGLSLMaterialState&					State;
	TArray<BYTE>&						Key;
	INT									KeyNum;		// Bytes of Key this walk wrote, Key keeps its allocation.
	FString*							Code;
	FLOAT								Time;
	INT									NumTemps;
	UBOOL								EnvSampled;
	INT									ReflE,
										ReflMask,
										Lit,		// The dynamic and static lighting, once applied.
										Light;		// All lighting multiplied into the colour.
	UBOOL								Beam;
	INT									Heat;
	UBOOL								Cube[GLSL_MAX_TEXTURES];
	FString*							ErrorString;
	UMaterial**							ErrorMaterial;

	// Fog colour of the pass. D3D9Drv overrides it so blended passes fade to their neutral colour.
	enum EFog { FOG_Normal, FOG_Black, FOG_Grey, FOG_White };
	INT		FogMode;

	FGLSLMaterialCompiler(FGLSLMaterialHost& InHost,const FGLSLMaterialInput& InS,FGLSLMaterialState& InState,TArray<BYTE>& InKey,FString* InCode,FString* InErrorString,UMaterial** InErrorMaterial)
	:	Host(InHost), S(InS), State(InState), Key(InKey), KeyNum(0), Code(InCode), NumTemps(0)
	,	EnvSampled(0), ReflE(INDEX_NONE), ReflMask(INDEX_NONE), Lit(INDEX_NONE), Light(INDEX_NONE), Beam(0), Heat(HEAT_None)
	,	ErrorString(InErrorString), ErrorMaterial(InErrorMaterial), FogMode(FOG_Normal)
	{
		Time = S.Viewport->Actor ? S.Viewport->Actor->Level->TimeSeconds : 0.f;
		appMemzero(Cube,sizeof(Cube));
	}

	void KeyBytes(const void* Bytes,INT Count)
	{
		if( KeyNum + Count > Key.Num() )
			Key.Add(KeyNum + Count - Key.Num());
		appMemcpy(&Key(KeyNum),Bytes,Count);
		KeyNum += Count;
	}

	void K(INT Value)
	{
		BYTE Byte = (BYTE)Value;
		KeyBytes(&Byte,1);
	}

	void Emit(const TCHAR* Fmt,...)
	{
		PTRINT Site = (PTRINT)Fmt;
		KeyBytes(&Site,sizeof(Site));
		if( Code )
		{
			TCHAR Line[1024];
			GET_VARARGS(Line,ARRAY_COUNT(Line),Fmt,Fmt);
			*Code += Line;
		}
	}

	INT Fail(const TCHAR* Message,UMaterial* Material)
	{
		if( ErrorString )
			*ErrorString = Message;
		if( ErrorMaterial )
			*ErrorMaterial = Material;
		return INDEX_NONE;
	}

	INT NewTemp()
	{
		return NumTemps++;
	}

	INT AddMatrix(const FMatrix& Matrix)
	{
		if( State.NumMatrices >= GLSL_MAX_MATRICES )
			return Fail(TEXT("Too many texture transforms"),NULL);
		State.Matrices[State.NumMatrices] = Matrix;
		return State.NumMatrices++;
	}

	INT Constant(FPlane Value,UBOOL GlobalColor=0)
	{
		if( State.NumConstants >= GLSL_MAX_CONSTANTS )
			return Fail(TEXT("Too many constant colours"),NULL);
		INT Slot = State.NumConstants++;
		State.Constants[Slot] = Value;
		if( GlobalColor )
			State.GlobalColorConstant = Slot;
		INT T = NewTemp();
		Emit(TEXT("\tvec4 r%i = c%i;\n"),T,Slot);
		return T;
	}

	// Texture coordinates as D3D's fixed function texture transforms produce them.
	INT TexCoord(const FGLSLModifierInfo& Mod)
	{
		BYTE Source = Mod.ModifyTextureTransforms ? Mod.TexCoordSource : TCS_Stream0;
		UBOOL UseMatrix = Mod.ModifyTextureTransforms && (Mod.Matrix != FMatrix::Identity || Mod.TexCoordProjected);
		FMatrix Matrix = Mod.Matrix;
		INT T = NewTemp();
		K(Source);

		if( Source <= TCS_Stream7 )
		{
			// Two coordinates are transformed as (u,v,1,0), so the translation sits in the third row.
			if( UseMatrix && Mod.TexCoordCount == TCN_2DCoords )
				Emit(TEXT("\tvec4 r%i = vec4(vTexCoord%i.xy, 1.0, 0.0);\n"),T,Source);
			else
				Emit(TEXT("\tvec4 r%i = vTexCoord%i;\n"),T,Source);
		}
		else if( Source == TCS_WorldCoords || Source == TCS_ProjectorCoords )
		{
			Emit(TEXT("\tvec4 r%i = vec4(vRestPos, 1.0);\n"),T);
			UseMatrix = Mod.Matrix != FMatrix::Identity || Mod.TexCoordProjected;
		}
		else if( Source == TCS_CameraCoords )
			Emit(TEXT("\tvec4 r%i = vec4(vCameraPos, 1.0);\n"),T);
		else
		{
			EnvSampled = 1;
			if( Source != TCS_WorldEnvMapCoords )
				Emit(TEXT("\tvec4 r%i = vec4(CameraReflection(), 1.0);\n"),T);
			else
			{
				Emit(TEXT("\tvec4 r%i = vec4(ProbeReflection(), 1.0);\n"),T);
				// Same transform as D3D9Drv, which applies the transposed world to texture matrix.
				Matrix = (S.WorldToCamera * Mod.Matrix).Transpose();
				UseMatrix = 1;
			}
		}

		if( UseMatrix )
		{
			INT Slot = AddMatrix(Matrix);
			if( Slot == INDEX_NONE )
				return INDEX_NONE;
			Emit(TEXT("\tr%i = m%i * r%i;\n"),T,Slot,T);
			if( Mod.TexCoordProjected && Mod.TexCoordCount == TCN_3DCoords )
				Emit(TEXT("\tr%i.xy /= r%i.z;\n"),T,T);
			else if( Mod.TexCoordProjected && Mod.TexCoordCount == TCN_4DCoords )
				Emit(TEXT("\tr%i.xyz /= r%i.w;\n"),T,T);
		}
		return T;
	}

	INT SampleTexture(FGLSLTexture* Texture,BYTE UClamp,BYTE VClamp,const FGLSLModifierInfo& Mod,UBOOL Detail=0)
	{
		if( State.NumTextures >= GLSL_MAX_TEXTURES )
			return Fail(TEXT("Too many textures"),NULL);
		INT Unit = State.NumTextures++;
		State.Textures[Unit] = Texture;
		Cube[Unit] = Texture && Texture->IsCubemap();
		State.SamplerFlags[Unit] = Cube[Unit] ? (GSF_ClampU | GSF_ClampV) : ((UClamp == TC_Clamp ? GSF_ClampU : 0) | (VClamp == TC_Clamp ? GSF_ClampV : 0));
		K(Cube[Unit]);

		INT TC = TexCoord(Mod);
		if( TC == INDEX_NONE )
			return INDEX_NONE;
		INT T = NewTemp();
		// The -0.5 mip bias sharpens like D3D9Drv's default, detail textures stay unbiased.
		if( Cube[Unit] )
			Emit(TEXT("\tvec4 r%i = texture(s%i, r%i.xyz, -0.5);\n"),T,Unit,TC);
		else if( Detail )
			Emit(TEXT("\tvec4 r%i = texture(s%i, r%i.xy);\n"),T,Unit,TC);
		else
			Emit(TEXT("\tvec4 r%i = texture(s%i, r%i.xy, -0.5);\n"),T,Unit,TC);
		return T;
	}

	// Three samples along the world axes, weighted by how squarely the surface faces each.
	INT SampleTriplanar(UTriplanarBitmapMaterial* Bitmap)
	{
		if( State.NumTextures >= GLSL_MAX_TEXTURES )
			return Fail(TEXT("Too many textures"),NULL);
		INT Unit = State.NumTextures++;
		State.Textures[Unit] = Host.CacheTexture(Bitmap->GetRenderInterface());
		Cube[Unit] = 0;
		State.SamplerFlags[Unit] = 0;
		K(Cube[Unit]);

		INT Scale = Constant(FPlane(Bitmap->WorldScale,0.f,0.f,0.f));
		INT Mean = Constant(Bitmap->Mean);
		if( Scale == INDEX_NONE || Mean == INDEX_NONE )
			return INDEX_NONE;
		INT P = NewTemp(), W = NewTemp(), T = NewTemp();
		Emit(TEXT("\tvec3 r%i = vRestPos * r%i.x;\n"),P,Scale);
		Emit(TEXT("\tvec3 r%i = abs(normalize(vWorldNormal));\n"),W);
		Emit(TEXT("\tr%i *= r%i; r%i *= r%i; r%i *= r%i;\n"),W,W,W,W,W,W);
		Emit(TEXT("\tr%i /= r%i.x + r%i.y + r%i.z;\n"),W,W,W,W);
		Emit(TEXT("\tvec4 r%i = texture(s%i, r%i.yz, -0.5) * r%i.x;\n"),T,Unit,P,W);
		Emit(TEXT("\tr%i += texture(s%i, r%i.xz, -0.5) * r%i.y;\n"),T,Unit,P,W);
		Emit(TEXT("\tr%i += texture(s%i, r%i.xy, -0.5) * r%i.z;\n"),T,Unit,P,W);
		Emit(TEXT("\tr%i.rgb = r%i.rgb + (r%i.rgb - r%i.rgb) * inversesqrt(dot(r%i, r%i));\n"),T,Mean,T,Mean,W,W);
		return T;
	}

	INT Sample(UBitmapMaterial* Bitmap,const FGLSLModifierInfo& Mod,UBOOL Detail=0)
	{
		if( UTriplanarBitmapMaterial* Triplanar = Cast<UTriplanarBitmapMaterial>(Bitmap) )
			return SampleTriplanar(Triplanar);
		UBitmapMaterial* Current = Bitmap->Get(S.Viewport->CurrentTime,S.Viewport);
		FBaseTexture* Base = Current ? Current->GetRenderInterface() : NULL;
		return SampleTexture(Base ? Host.CacheTexture(Base) : NULL,Bitmap->UClampMode,Bitmap->VClampMode,Mod,Detail);
	}

	INT Combined(UMaterial* InMaterial,FGLSLModifierInfo Mod)
	{
		UVertexColor*		VertexColor;
		UConstantMaterial*	ConstantMaterial;
		UBitmapMaterial*	Bitmap;
		UCombiner*			Combiner;

		if( !InMaterial )
		{
			INT T = NewTemp();
			Emit(TEXT("\tvec4 r%i = vec4(1.0);\n"),T);
			return T;
		}
		if( (VertexColor = CheckMaterial<UVertexColor,MT_VertexColor>(Time,InMaterial,&Mod)) != NULL )
		{
			INT T = NewTemp();
			Emit(TEXT("\tvec4 r%i = vDiffuse;\n"),T);
			return T;
		}
		if( (ConstantMaterial = CheckMaterial<UConstantMaterial,MT_ConstantMaterial>(Time,InMaterial,&Mod)) != NULL )
			return Constant(ConstantMaterial->GetColor(Time).Plane());
		if( (Bitmap = CheckMaterial<UBitmapMaterial,MT_BitmapMaterial>(Time,InMaterial,&Mod)) != NULL )
			return Sample(Bitmap,Mod);
		if( (Combiner = CheckMaterial<UCombiner,MT_Combiner>(Time,InMaterial,&Mod)) != NULL )
			return CombinerMaterial(Combiner,Mod);
		return Fail(TEXT("Only bitmaps, constants, vertex colours and combiners can be combined"),InMaterial);
	}

	INT CombinerMaterial(UCombiner* Combiner,const FGLSLModifierInfo& Mod)
	{
		if( !Combiner->Material1 )
			return Fail(TEXT("Combiner must specify Material1"),Combiner);

		INT A = Combined(Combiner->Material1,Mod);
		INT B = Combined(Combiner->Material2,Mod);
		if( A == INDEX_NONE || B == INDEX_NONE )
			return INDEX_NONE;

		// Without a mask D3D9Drv blends by the alpha of the operand it loads first, the non bitmap one.
		UBOOL Swapped = !CheckMaterial<UBitmapMaterial,MT_BitmapMaterial>(Time,Combiner->Material2)
			|| (Combiner->InvertMask && CheckMaterial<UBitmapMaterial,MT_BitmapMaterial>(Time,Combiner->Material1) && Combiner->Mask == Combiner->Material2);

		INT M, MaskSource;
		if( !Combiner->Mask )
			M = (MaskSource = Swapped) ? B : A;
		else if( Combiner->Mask == Combiner->Material1 )
			M = A, MaskSource = 0;
		else if( Combiner->Mask == Combiner->Material2 )
			M = B, MaskSource = 1;
		else if( (M = Combined(Combiner->Mask,Mod)) == INDEX_NONE )
			return INDEX_NONE;
		else
			MaskSource = 2;
		K(MaskSource);

		INT Mask = NewTemp();
		if( Combiner->Mask && Combiner->InvertMask )
			Emit(TEXT("\tfloat r%i = 1.0 - r%i.a;\n"),Mask,M);
		else
			Emit(TEXT("\tfloat r%i = r%i.a;\n"),Mask,M);

		INT T = NewTemp();
		switch( Combiner->CombineOperation )
		{
		case CO_Use_Color_From_Material1:
			Emit(TEXT("\tvec4 r%i = vec4(r%i.rgb, 0.0);\n"),T,A);
			break;
		case CO_Use_Color_From_Material2:
			Emit(TEXT("\tvec4 r%i = vec4(r%i.rgb, 0.0);\n"),T,B);
			break;
		case CO_Multiply:
			if( Combiner->Modulate4X )
				Emit(TEXT("\tvec4 r%i = vec4(clamp(r%i.rgb * r%i.rgb * 4.0, 0.0, 1.0), 0.0);\n"),T,A,B);
			else if( Combiner->Modulate2X )
				Emit(TEXT("\tvec4 r%i = vec4(clamp(r%i.rgb * r%i.rgb * 2.0, 0.0, 1.0), 0.0);\n"),T,A,B);
			else
				Emit(TEXT("\tvec4 r%i = vec4(r%i.rgb * r%i.rgb, 0.0);\n"),T,A,B);
			break;
		case CO_Add:
			Emit(TEXT("\tvec4 r%i = vec4(clamp(r%i.rgb + r%i.rgb, 0.0, 1.0), 0.0);\n"),T,A,B);
			break;
		case CO_Subtract:
			// D3D9Drv computes Material2 minus Material1, and content is tuned to it.
			Emit(TEXT("\tvec4 r%i = vec4(clamp(r%i.rgb - r%i.rgb, 0.0, 1.0), 0.0);\n"),T,B,A);
			break;
		case CO_AlphaBlend_With_Mask:
			Emit(TEXT("\tvec4 r%i = vec4(mix(r%i.rgb, r%i.rgb, r%i), 0.0);\n"),T,A,B,Mask);
			break;
		case CO_Add_With_Mask_Modulation:
			if( Combiner->Mask )
				Emit(TEXT("\tvec4 r%i = vec4(clamp(r%i.rgb + r%i.rgb * r%i, 0.0, 1.0), 0.0);\n"),T,B,A,Mask);
			else
				Emit(TEXT("\tvec4 r%i = vec4(clamp(r%i.rgb + r%i.rgb * r%i.a, 0.0, 1.0), 0.0);\n"),T,B,A,B);
			break;
		case CO_Use_Color_From_Mask:
		default:
			Emit(TEXT("\tvec4 r%i = vec4(r%i.rgb, 0.0);\n"),T,M);
			break;
		}

		switch( Combiner->AlphaOperation )
		{
		case AO_Multiply:
			Emit(TEXT("\tr%i.a = r%i.a * r%i.a;\n"),T,A,B);
			break;
		case AO_Add:
			Emit(TEXT("\tr%i.a = clamp(r%i.a + r%i.a, 0.0, 1.0);\n"),T,A,B);
			break;
		case AO_Use_Alpha_From_Material1:
			Emit(TEXT("\tr%i.a = r%i.a;\n"),T,A);
			break;
		case AO_Use_Alpha_From_Material2:
			Emit(TEXT("\tr%i.a = r%i.a;\n"),T,B);
			break;
		case AO_Use_Mask:
		default:
			Emit(TEXT("\tr%i.a = r%i;\n"),T,Mask);
			break;
		}
		return T;
	}

	// Static and dynamic lighting, Options.z doubles it like D3D9Drv's MODULATE2X stages.
	INT ApplyLighting(INT C,UBOOL Diffuse,UBOOL Lightmap)
	{
		if( Diffuse )
		{
			Lit = NewTemp();
			Emit(TEXT("\tvec4 r%i = Lighting();\n"),Lit);
			Light = NewTemp();
			Emit(TEXT("\tvec3 r%i = r%i.rgb * (1.0 + Options.z);\n"),Light,Lit);
			Emit(TEXT("\tr%i = vec4(clamp(r%i.rgb * r%i, 0.0, 1.0), r%i.a * r%i.a);\n"),C,C,Light,C,Lit);
		}
		if( Lightmap )
		{
			FGLSLModifierInfo Mod;
			Mod.SetSource(TCS_Stream1,FMatrix::Identity);
			INT LM = SampleTexture(S.Lightmap,TC_Clamp,TC_Clamp,Mod);
			if( LM == INDEX_NONE )
				return INDEX_NONE;
			State.SamplerFlags[State.NumTextures - 1] |= GSF_Isotropic;
			Emit(TEXT("\tr%i.rgb = clamp(r%i.rgb * r%i.rgb * (1.0 + Options.z), 0.0, 1.0);\n"),C,C,LM);
			if( Light == INDEX_NONE )
			{
				Light = NewTemp();
				Emit(TEXT("\tvec3 r%i = vec3(1.0);\n"),Light);
			}
			Emit(TEXT("\tr%i *= r%i.rgb * (1.0 + Options.z);\n"),Light,LM);
		}
		return C;
	}

	INT ApplyDetail(INT C,UMaterial* DetailMaterial,FLOAT Scale,FGLSLModifierInfo Mod)
	{
		if( !DetailMaterial )
			return C;
		Mod.ModifyTextureTransforms = 1;
		Mod.Matrix *= FMatrix(FPlane(Scale,0,0,0),FPlane(0,Scale,0,0),FPlane(0,0,1,0),FPlane(0,0,0,1));
		UBitmapMaterial* Bitmap = CheckMaterial<UBitmapMaterial,MT_BitmapMaterial>(Time,DetailMaterial,&Mod);
		if( !Bitmap )
			return C;
		INT D = Sample(Bitmap,Mod,1);
		if( D == INDEX_NONE )
			return INDEX_NONE;
		Emit(TEXT("\tr%i.rgb = clamp(r%i.rgb * r%i.rgb * 2.0, 0.0, 1.0);\n"),C,C,D);
		return C;
	}

	void SetBlend(BYTE Src,BYTE Dst,INT Fog)
	{
		State.SrcBlend	= Src;
		State.DstBlend	= Dst;
		FogMode			= Fog;
	}

	void ApplyFinalBlend(const FGLSLModifierInfo& Mod)
	{
		switch( Mod.FrameBufferBlending )
		{
		case FB_Overwrite:								SetBlend(GB_One,GB_Zero,FOG_Normal); break;
		case FB_AlphaBlend:								SetBlend(GB_SrcAlpha,GB_OneMinusSrcAlpha,FOG_Normal); break;
		case FB_AlphaModulate_MightNotFogCorrectly:		SetBlend(GB_One,GB_OneMinusSrcAlpha,FOG_Black); break;
		case FB_Modulate:								SetBlend(GB_DstColor,GB_SrcColor,FOG_Grey); break;
		case FB_Translucent:							SetBlend(GB_One,GB_OneMinusSrcColor,FOG_Black); break;
		case FB_Darken:									SetBlend(GB_Zero,GB_OneMinusSrcColor,FOG_Black); break;
		case FB_Brighten:								SetBlend(GB_SrcAlpha,GB_One,FOG_Black); break;
		case FB_Invisible:								SetBlend(GB_Zero,GB_One,FOG_Black); break;
		}
		State.ZWrite	= Mod.ZWrite;
		State.ZTest		= Mod.ZTest;
		State.TwoSided	= Mod.TwoSided;
		State.AlphaTest	= Mod.AlphaTest;
		State.AlphaRef	= Mod.AlphaRef / 255.f;
	}

	// The ColorModifier tint. D3D9Drv doubles it under 2x lighting and content is tuned to that.
	INT ApplyColorModifier(INT C,const FGLSLModifierInfo& Mod)
	{
		if( !Mod.ModifyColor )
			return C;
		if( Mod.AlphaBlend && State.SrcBlend == GB_One && State.DstBlend == GB_Zero )
			SetBlend(GB_SrcAlpha,GB_OneMinusSrcAlpha,FogMode);
		State.TwoSided |= Mod.TwoSided;
		INT Tint = Constant(Mod.Color.Plane(),1);
		if( Tint == INDEX_NONE )
			return INDEX_NONE;
		Emit(TEXT("\tr%i = vec4(clamp(r%i.rgb * r%i.rgb * (1.0 + Options.z), 0.0, 1.0), r%i.a * r%i.a);\n"),C,C,Tint,C,Tint);
		if( ReflE != INDEX_NONE )
			Emit(TEXT("\tr%i *= r%i.rgb * (1.0 + Options.z);\n"),ReflE,Tint);
		return C;
	}

	const TCHAR* FogTarget()
	{
		static const TCHAR* Targets[] = { TEXT("FogColor.rgb"), TEXT("vec3(0.0)"), TEXT("vec3(0.498)"), TEXT("vec3(1.0)") };
		return Targets[FogMode];
	}

	void Output(INT C)
	{
		K(Beam);
		if( Beam )
		{
			if( State.SrcBlend == GB_SrcAlpha )
				Emit(TEXT("\tr%i.rgb *= r%i.a;\n"),C,C);
			// Fading toward the silhouette makes the flat cone read as a volume, fading near the camera
			// keeps it from popping when driving through it, and far away the boost would glare.
			Emit(TEXT("\tr%i.rgb *= 1.2 * pow(abs(dot(normalize(mat3(WorldToCamera) * vWorldNormal), normalize(vCameraPos))), 1.5) * smoothstep(32.0, 160.0, length(vCameraPos)) * mix(1.0, 0.5, smoothstep(1500.0, 5000.0, length(vCameraPos)));\n"),C);
			SetBlend(GB_One,GB_One,FOG_Black);
			State.ZWrite	= 0;
			State.TwoSided	= 1;
			State.AlphaTest	= 0;
			State.Beam		= 1;
		}
		K(FogMode);
		K(State.AlphaTest);
		if( State.AlphaTest )
		{
			// Multisampling smooths triangle edges, not the outline a plant's texture cuts. Its alpha becomes how
			// much of the pixel the outline covers. A tree's leaves that only drop their clear texels blend
			// softly from zero and have no outline to sharpen.
			UBOOL Sharpened = 0;
			if( State.AlphaRef > 0.f && S.Instanced && State.SrcBlend == GB_SrcAlpha && State.DstBlend == GB_OneMinusSrcAlpha )
			{
				K(appRound(State.AlphaRef * 255.f));
				Emit(TEXT("\tr%i.a = clamp((r%i.a - %f) / max(fwidth(r%i.a), 0.0001) + 0.5, 0.0, 1.0);\n"),C,C,State.AlphaRef,C);
				State.AlphaRef = 0.f;
				Sharpened = 1;
			}
			// What else cuts an outline, fences, grates and leaves drawn solid, covers as many samples as the
			// sharpened alpha covers of the pixel, rotated from pixel to pixel so the resolve dithers evenly.
			// The alpha itself goes on to the heat haze. Instanced foliage ands it with its fade.
			if( !Sharpened )
				// A shader that writes the mask anywhere leaves it undefined where it does not, which Metal
				// takes as no samples. Single sampled targets, such as the HUD's, keep them all.
				Emit(TEXT("#ifdef NUM_SAMPLES\n")
					 TEXT("%s")
					 TEXT("\tif (NUM_SAMPLES > 1)\n")
					 TEXT("\t{\n")
					 TEXT("\t\tint Covered = int(clamp((r%i.a - AlphaRef) / max(fwidth(r%i.a), 0.0001) + 0.5, 0.0, 1.0) * float(NUM_SAMPLES) + 0.5);\n")
					 TEXT("\t\tif (Covered == 0) discard;\n")
					 TEXT("\t\tint All = (1 << NUM_SAMPLES) - 1, Turn = (int(gl_FragCoord.x) + 2 * int(gl_FragCoord.y)) & (NUM_SAMPLES - 1), Bits = (1 << Covered) - 1;\n")
					 TEXT("\t\tgl_SampleMask[0] = %s((Bits << Turn) | (Bits >> (NUM_SAMPLES - Turn))) & All;\n")
					 TEXT("\t}\n")
					 TEXT("\telse\n")
					 TEXT("#endif\n"),S.Instanced ? TEXT("") : TEXT("\tgl_SampleMask[0] = -1;\n"),C,C,S.Instanced ? TEXT("Mask & ") : TEXT(""));
			Emit(TEXT("\tif (r%i.a <= AlphaRef) discard;\n"),C);
		}
		Emit(TEXT("\tFragColor = vec4(ApplyFog(r%i.rgb, %s), r%i.a);\n"),C,FogTarget(),C);
		// Blended draws leave the reflection of the surface below. Modulating and darkening scale it like
		// the colour, other blends keep it whole, as attachments share the blend and the alpha cannot
		// both weight and hold the reflectivity.
		UBOOL	Opaque = State.SrcBlend == GB_One && State.DstBlend == GB_Zero && State.ZWrite,
				Scales = State.DstBlend == GB_SrcColor || (State.SrcBlend == GB_Zero && State.DstBlend == GB_OneMinusSrcColor);
		if( Opaque && ReflE != INDEX_NONE )
			Emit(TEXT("\tReflection = vec4(ApplyFog(r%i, vec3(0.0)), ApplyFog(vec3(r%i), vec3(0.0)).x);\n"),ReflE,ReflMask);
		else if( Scales )
			Emit(TEXT("\tReflection = vec4(FragColor.rgb, dot(FragColor.rgb, vec3(0.299, 0.587, 0.114)));\n"));
		else
			Emit(TEXT("\tReflection = vec4(0.0);\n"));
		// Dividing out the lighting in float keeps the albedo exact in the dark, where the bounce matters
		// most, and keeps detail textures and tints. Lit layers blended over each other blend it alike.
		UBOOL Layered = (State.SrcBlend == GB_SrcAlpha && State.DstBlend == GB_OneMinusSrcAlpha) || (State.SrcBlend == GB_One && State.DstBlend == GB_One);
		K(Opaque | Scales << 1 | Layered << 2);
		if( Light != INDEX_NONE && (Opaque || Layered) )
			Emit(TEXT("\tAlbedo = vec4(ApplyFog(min(r%i.rgb / max(r%i, vec3(0.004)), 1.0), vec3(0.0)), r%i.a);\n"),C,Light,C);
		else if( Scales )
			Emit(TEXT("\tAlbedo = FragColor;\n"));
		else
			Emit(TEXT("\tAlbedo = vec4(0.0);\n"));
		// The heat haze reads how hot the world looks from its alpha, which is how much it glows. Hot
		// names on solid surfaces are mostly scenery, only lava glows without blending, by how red it
		// is, and half so a whole floor of it stays calm. Its translucent layers are crust and flow
		// drawn over rock as much as over lava, their coverage says nothing about heat. Where the alpha
		// weights the blend of the other hot draws it stays, it is the coverage already.
		UBOOL	Blended = !(State.SrcBlend == GB_One && State.DstBlend == GB_Zero);
		INT		Hot = Beam || Scales ? HEAT_None : Heat == HEAT_Hot ? (Blended || State.AlphaTest ? HEAT_Hot : HEAT_None)
					: Heat == HEAT_Lava && !Blended ? HEAT_Lava : HEAT_None;
		K(Hot);
		State.Heat = Hot != HEAT_None;
		if( Hot && State.SrcBlend != GB_SrcAlpha && State.DstBlend != GB_OneMinusSrcAlpha )
			Emit(Hot == HEAT_Lava ? TEXT("\tFragColor.a = mix(FragColor.a, 0.5 * smoothstep(0.4, 0.8, FragColor.r - FragColor.b), FogUp.w);\n") : TEXT("\tFragColor.a = mix(FragColor.a, max(FragColor.r, max(FragColor.g, FragColor.b)), FogUp.w);\n"));
		// Whatever solid covers a hot surface hides its heat too.
		else if( !Hot && !Blended )
			Emit(TEXT("\tFragColor.a *= 1.0 - FogUp.w;\n"));
	}

	UBOOL Shader(UShader* Shader,FGLSLModifierInfo Mod)
	{
		UBOOL	Unlit		= Shader->SelfIllumination && !Shader->SelfIlluminationMask;
		UMaterial*	Diffuse	= Unlit ? Shader->SelfIllumination : Shader->Diffuse;
		UMaterial*	Opacity	= Mod.ModifyOpacity ? Mod.Opacity : Shader->Opacity;
		UBOOL	OpacityUsesBase	= !(Mod.ModifyOpacity && Mod.OpacityOverrideTexModifier);
		UBOOL	SelfIllumination = !Unlit && Shader->SelfIllumination;
		K(Unlit);
		K(Opacity != NULL);
		K(SelfIllumination);

		// Blending first, the opacity composition depends on it.
		if( Mod.ModifyFramebufferBlending )
			ApplyFinalBlend(Mod);
		else
		{
			switch( Shader->OutputBlending )
			{
			case OB_Normal:
				if( Opacity )
				{
					SetBlend(GB_SrcAlpha,GB_OneMinusSrcAlpha,FOG_Normal);
					State.AlphaTest	= 1;
					State.ZWrite	= 0;
				}
				break;
			case OB_Masked:
				State.AlphaTest	= 1;
				State.AlphaRef	= 127 / 255.f;
				break;
			case OB_Modulate:		SetBlend(GB_DstColor,GB_SrcColor,FOG_Grey); State.ZWrite = 0; break;
			case OB_Translucent:	SetBlend(GB_One,GB_One,FOG_Black); State.ZWrite = 0; break;
			case OB_Brighten:		SetBlend(GB_One,GB_OneMinusSrcColor,FOG_Black); State.ZWrite = 0; break;
			case OB_Darken:			SetBlend(GB_Zero,GB_OneMinusSrcColor,FOG_Black); State.ZWrite = 0; break;
			case OB_Invisible:		SetBlend(GB_Zero,GB_One,FOG_Normal); State.ZWrite = 0; break;
			}
			State.TwoSided = Shader->TwoSided;
		}

		INT C = Combined(Diffuse,Mod);
		if( C == INDEX_NONE )
			return 0;
		if( !Unlit && ApplyLighting(C,S.UseStaticLighting || S.UseDynamicLighting,S.Lightmap != NULL) == INDEX_NONE )
			return 0;

		INT SI = INDEX_NONE, SIMask = INDEX_NONE;
		if( SelfIllumination )
		{
			if( (SI = Combined(Shader->SelfIllumination,Mod)) == INDEX_NONE )
				return 0;
			SIMask = Shader->SelfIlluminationMask == Shader->SelfIllumination ? SI : Combined(Shader->SelfIlluminationMask,Mod);
			if( SIMask == INDEX_NONE )
				return 0;
		}

		INT		Spec = INDEX_NONE, SpecMask = INDEX_NONE;
		UBOOL	EnvSpecular = 0;
		if( Shader->Specular )
		{
			EnvSampled = 0;
			if( (Spec = Combined(Shader->Specular,Mod)) == INDEX_NONE )
				return 0;
			EnvSpecular = EnvSampled && !Shader->ModulateSpecular2X;
			if( !Shader->SpecularityMask )
				Emit(TEXT("\tfloat r%i = 1.0;\n"),SpecMask = NewTemp());
			else if( Shader->SpecularityMask == Shader->Diffuse )
				Emit(TEXT("\tfloat r%i = r%i.a;\n"),SpecMask = NewTemp(),C);
			else
			{
				INT M = Combined(Shader->SpecularityMask,Mod);
				if( M == INDEX_NONE )
					return 0;
				Emit(TEXT("\tfloat r%i = r%i.a;\n"),SpecMask = NewTemp(),M);
			}
			// Unlike D3D9Drv, highlights and reflections fade where the mesh is in shade.
			if( Lit != INDEX_NONE )
				Emit(TEXT("\tr%i *= smoothstep(0.15, 0.6, dot(r%i.rgb, vec3(0.299, 0.587, 0.114)) * (1.0 + Options.z));\n"),SpecMask,Lit);
		}

		if( !Opacity )
		{
			if( SelfIllumination )
				Emit(TEXT("\tr%i.rgb = mix(r%i.rgb, r%i.rgb, r%i.a);\n"),C,C,SI,SIMask);
			UMaterial*	DetailMaterial	= Shader->Detail;
			FLOAT		DetailScale		= Shader->DetailScale;
			if( !DetailMaterial )
			{
				UTexture* DiffuseTexture = CheckMaterial<UTexture,MT_Texture>(Time,Diffuse);
				DetailMaterial	= DiffuseTexture ? DiffuseTexture->Detail : NULL;
				DetailScale		= DiffuseTexture ? DiffuseTexture->DetailScale : 8.f;
			}
			if( ApplyDetail(C,DetailMaterial,DetailScale,Mod) == INDEX_NONE )
				return 0;
			if( Spec != INDEX_NONE )
			{
				if( Shader->ModulateSpecular2X )
					Emit(TEXT("\tr%i.rgb = clamp(r%i.rgb * r%i.rgb * 2.0, 0.0, 1.0);\n"),C,C,Spec);
				else
				{
					// What the clamp let through is the env map's real share of the colour.
					if( EnvSpecular )
					{
						ReflE = NewTemp();
						ReflMask = SpecMask;
						Emit(TEXT("\tvec3 r%i = min(r%i.rgb, 1.0);\n"),ReflE,C);
					}
					Emit(TEXT("\tr%i.rgb = clamp(r%i.rgb + r%i.rgb * r%i, 0.0, 1.0);\n"),C,C,Spec,SpecMask);
					if( EnvSpecular )
						Emit(TEXT("\tr%i = r%i.rgb - r%i;\n"),ReflE,C,ReflE);
				}
			}
			if( ApplyColorModifier(C,Mod) == INDEX_NONE )
				return 0;
			Output(C);
			return 1;
		}

		if( Opacity != Diffuse )
		{
			INT O = Combined(Opacity,OpacityUsesBase ? Mod : FGLSLModifierInfo());
			if( O == INDEX_NONE )
				return 0;
			Emit(TEXT("\tr%i.a = r%i.a;\n"),C,O);
		}
		if( ApplyColorModifier(C,Mod) == INDEX_NONE )
			return 0;

		UBOOL Premultiply = !Beam && (SelfIllumination || Spec != INDEX_NONE) && State.SrcBlend == GB_SrcAlpha && State.DstBlend == GB_OneMinusSrcAlpha;
		K(Premultiply);
		if( !Premultiply )
		{
			if( SelfIllumination )
				Emit(TEXT("\tr%i.rgb = mix(r%i.rgb, r%i.rgb, r%i.a * r%i.a);\n"),C,C,SI,SIMask,C);
			if( Spec != INDEX_NONE )
			{
				if( Shader->ModulateSpecular2X )
					Emit(TEXT("\tr%i.rgb = clamp(r%i.rgb * r%i.rgb * 2.0, 0.0, 1.0);\n"),C,C,Spec);
				else
					Emit(TEXT("\tr%i.rgb = clamp(r%i.rgb + r%i.rgb * r%i, 0.0, 1.0);\n"),C,C,Spec,SpecMask);
			}
			Output(C);
			return 1;
		}

		// D3D9Drv draws self illumination and specular as extra blended passes over
		// the alpha blended base. With premultiplied alpha one pass gives the same result.
		SetBlend(GB_One,GB_OneMinusSrcAlpha,FogMode);
		K(State.AlphaTest);
		if( State.AlphaTest )
			Emit(TEXT("\tif (r%i.a <= AlphaRef) discard;\n"),C);
		INT Glow = NewTemp();
		if( SelfIllumination )
			Emit(TEXT("\tfloat r%i = r%i.a * r%i.a;\n"),Glow,SIMask,C);
		else
			Emit(TEXT("\tfloat r%i = 0.0;\n"),Glow);
		Emit(TEXT("\tvec3 r%i = ApplyFog(r%i.rgb, FogColor.rgb) * r%i.a * (1.0 - r%i);\n"),NewTemp(),C,C,Glow);
		INT Base = NumTemps - 1;
		if( SelfIllumination )
			Emit(TEXT("\tr%i += ApplyFog(r%i.rgb, FogColor.rgb) * r%i;\n"),Base,SI,Glow);
		if( Spec != INDEX_NONE )
			Emit(TEXT("\tr%i += ApplyFog(r%i.rgb * r%i, vec3(0.0));\n"),Base,Spec,SpecMask);
		Emit(TEXT("\tFragColor = vec4(r%i, r%i.a + r%i - r%i.a * r%i);\n"),Base,C,Glow,C,Glow);
		// Puddle decals mask colour and reflectivity with one texture, so the opacity is the reflectivity.
		// The fog hides it like the rest of the surface.
		State.Reflectivity = EnvSpecular;
		if( EnvSpecular )
			Emit(TEXT("\tReflection = vec4(ApplyFog(r%i.rgb * r%i, vec3(0.0)), FragColor.a * ApplyFog(vec3(1.0), vec3(0.0)).x);\n"),Spec,SpecMask);
		else
			Emit(TEXT("\tReflection = vec4(0.0);\n"));
		Emit(TEXT("\tAlbedo = vec4(0.0);\n"));
		return 1;
	}

	UBOOL Simple(UMaterial* Material,FGLSLModifierInfo Mod)
	{
		UMaterial*	DetailMaterial = NULL;
		FLOAT		DetailScale = 8.f;
		UTexture*	Texture = Cast<UTexture>(Material);
		if( Texture )
		{
			if( !Mod.ModifyFramebufferBlending && Texture->bMasked )
			{
				Mod.ModifyFramebufferBlending	= 1;
				Mod.FrameBufferBlending			= (Mod.ModifyColor && Mod.AlphaBlend) ? FB_AlphaBlend : FB_Overwrite;
				Mod.AlphaTest					= 1;
				Mod.AlphaRef					= 127;
			}
			else if( !Mod.ModifyFramebufferBlending && Texture->bAlphaTexture )
			{
				Mod.ModifyFramebufferBlending	= 1;
				Mod.FrameBufferBlending			= FB_AlphaBlend;
				Mod.AlphaTest					= 1;
				Mod.AlphaRef					= 0;
			}
			if( !Mod.ModifyColor )
				Mod.TwoSided = Texture->bTwoSided;
			DetailMaterial	= Texture->Detail;
			DetailScale		= Texture->DetailScale;
		}

		INT C = Combined(Material,Mod);
		if( C == INDEX_NONE || ApplyLighting(C,S.UseStaticLighting || S.UseDynamicLighting,S.Lightmap != NULL) == INDEX_NONE )
			return 0;
		if( Mod.ModifyFramebufferBlending )
			ApplyFinalBlend(Mod);
		else
			State.TwoSided = Mod.TwoSided;
		if( ApplyColorModifier(C,Mod) == INDEX_NONE || ApplyDetail(C,DetailMaterial,DetailScale,Mod) == INDEX_NONE )
			return 0;
		Output(C);
		return 1;
	}

	UBOOL Particle(UParticleMaterial* Particle)
	{
		switch( Particle->ParticleBlending )
		{
		case PTDS_Regular:								SetBlend(GB_One,GB_Zero,FOG_Normal); break;
		case PTDS_AlphaBlend:							SetBlend(GB_SrcAlpha,GB_OneMinusSrcAlpha,FOG_Normal); break;
		case PTDS_AlphaModulate_MightNotFogCorrectly:	SetBlend(GB_One,GB_OneMinusSrcAlpha,FOG_Black); break;
		case PTDS_Modulated:							SetBlend(GB_DstColor,GB_SrcColor,FOG_Grey); break;
		case PTDS_Translucent:							SetBlend(GB_One,GB_One,FOG_Black); break;
		case PTDS_Darken:								SetBlend(GB_Zero,GB_OneMinusSrcColor,FOG_Black); break;
		case PTDS_Brighten:								SetBlend(GB_One,GB_OneMinusSrcColor,FOG_Black); break;
		}
		State.ZWrite	= Particle->ZWrite;
		State.ZTest		= Particle->ZTest;
		State.TwoSided	= Particle->RenderTwoSided;
		State.AlphaTest	= Particle->AlphaTest;
		State.AlphaRef	= Particle->AlphaRef / 255.f;

		UBitmapMaterial* Bitmap = Particle->BitmapMaterial;
		INT C;
		if( !Bitmap )
			Emit(TEXT("\tvec4 r%i = vec4(1.0);\n"),C = NewTemp());
		else if( Particle->BlendBetweenSubdivisions )
		{
			FGLSLModifierInfo Second;
			Second.SetSource(TCS_Stream1,FMatrix::Identity);
			INT T0 = Sample(Bitmap,FGLSLModifierInfo());
			INT T1 = Sample(Bitmap,Second);
			if( T0 == INDEX_NONE || T1 == INDEX_NONE )
				return 0;
			Emit(TEXT("\tvec4 r%i = mix(r%i, r%i, vDiffuse.a);\n"),C = NewTemp(),T0,T1);
			Emit(TEXT("\tr%i.rgb *= vDiffuse.rgb;\n"),C);
		}
		else
		{
			INT T = Sample(Bitmap,FGLSLModifierInfo());
			if( T == INDEX_NONE )
				return 0;
			// SetGlobalColor supplies the tint of mesh particles.
			INT Tint;
			if( Particle->UseTFactor )
				Tint = Constant(FPlane(0,0,0,0),1);
			else
				Emit(TEXT("\tvec4 r%i = vDiffuse;\n"),Tint = NewTemp());
			if( Tint == INDEX_NONE )
				return 0;
			if( Particle->ParticleBlending == PTDS_Modulated )
				Emit(TEXT("\tvec4 r%i = mix(r%i, r%i, vDiffuse.a);\n"),C = NewTemp(),Tint,T);
			else
				Emit(TEXT("\tvec4 r%i = r%i * r%i;\n"),C = NewTemp(),T,Tint);
		}

		INT NumProjectors = Particle->AcceptsProjectors ? Clamp(Particle->NumProjectors,0,8) : 0;
		for( INT i=0; i<NumProjectors; i++ )
		{
			FParticleProjectorInfo& Projector = Particle->Projectors[i];
			if( !Projector.BitmapMaterial )
				continue;
			FGLSLModifierInfo Mod;
			Mod.SetSource(TCS_WorldCoords,Projector.Matrix,TCN_3DCoords,Projector.Projected);
			INT P = Sample(Projector.BitmapMaterial,Mod);
			if( P == INDEX_NONE )
				return 0;
			if( Projector.BlendMode == PB_AlphaBlend )
				Emit(TEXT("\tr%i.rgb = mix(r%i.rgb, r%i.rgb, r%i.a);\n"),C,C,P,P);
			else if( Projector.BlendMode == PB_Add )
				Emit(TEXT("\tr%i.rgb = clamp(r%i.rgb * r%i.rgb * 2.0, 0.0, 1.0);\n"),C,C,P);
			else
				Emit(TEXT("\tr%i.rgb *= r%i.rgb;\n"),C,P);
		}
		Output(C);
		return 1;
	}

	UBOOL Terrain(UTerrainMaterial* Terrain)
	{
		UBOOL Lit = S.UseStaticLighting || S.UseDynamicLighting;
		K(Terrain->RenderMethod);
		K(Lit);

		if( Terrain->RenderMethod == RM_AlphaMap )
		{
			FTerrainMaterialLayer& Layer = Terrain->Layers(0);
			FGLSLModifierInfo Mod;
			Mod.SetSource(TCS_WorldCoords,Layer.TextureMatrix);

			UBitmapMaterial* Bitmap = CheckMaterial<UBitmapMaterial,MT_BitmapMaterial>(Time,Layer.Texture,&Mod);
			if( !Bitmap )
			{
				// A shader layer, faded in by the alpha map on all but the first pass.
				UShader* LayerShader = CheckMaterial<UShader,MT_Shader>(Time,Layer.Texture,&Mod);
				Mod.SetSource(TCS_WorldCoords,Mod.Matrix);
				if( !LayerShader )
				{
					Fail(TEXT("Terrain layers must be Shaders or BitmapMaterials"),Layer.Texture);
					return 0;
				}
				if( !Terrain->FirstPass )
				{
					Mod.ModifyOpacity				= 1;
					Mod.Opacity						= Layer.AlphaWeight;
					Mod.OpacityOverrideTexModifier	= 1;
				}
				return Shader(LayerShader,Mod);
			}

			if( !Terrain->FirstPass )
			{
				SetBlend(GB_SrcAlpha,GB_OneMinusSrcAlpha,FOG_Normal);
				State.AlphaTest = 1;
			}
			INT C = Sample(Bitmap,Mod);
			INT W = Layer.AlphaWeight ? Sample(Layer.AlphaWeight,FGLSLModifierInfo()) : Constant(FPlane(1,1,1,1));
			if( C == INDEX_NONE || W == INDEX_NONE )
				return 0;
			if( Lit )
			{
				Light = NewTemp();
				Emit(TEXT("\tvec3 r%i = Lighting().rgb * 2.0;\n"),Light);
				Emit(TEXT("\tr%i.rgb = clamp(r%i.rgb * r%i, 0.0, 1.0);\n"),C,C,Light);
			}
			K(Bitmap->IsTransparent());
			if( Bitmap->IsTransparent() )
				Emit(TEXT("\tr%i.a *= r%i.a;\n"),C,W);
			else
				Emit(TEXT("\tr%i.a = r%i.a;\n"),C,W);
			Output(C);
			return 1;
		}

		if( !Terrain->FirstPass )
		{
			SetBlend(GB_One,GB_One,FOG_Black);
			State.ZWrite = 0;
		}
		INT C = NewTemp();
		Emit(TEXT("\tvec4 r%i = vec4(0.0, 0.0, 0.0, 1.0);\n"),C);
		INT L = Light = NewTemp();
		Emit(TEXT("\tvec3 r%i = Lighting().rgb * 2.0;\n"),L);

		INT Combined = INDEX_NONE;
		if( Terrain->RenderMethod == RM_CombinedWeightMap && (Combined = Sample(Terrain->Layers(0).AlphaWeight,FGLSLModifierInfo())) == INDEX_NONE )
			return 0;
		K(Terrain->Layers.Num());
		for( INT i=0; i<Terrain->Layers.Num() && i<4; i++ )
		{
			FTerrainMaterialLayer& Layer = Terrain->Layers(i);
			FGLSLModifierInfo Mod;
			Mod.SetSource(TCS_WorldCoords,Layer.TextureMatrix);
			UBitmapMaterial* Bitmap = CheckMaterial<UBitmapMaterial,MT_BitmapMaterial>(Time,Layer.Texture,&Mod);
			if( !Bitmap )
			{
				Fail(TEXT("Weight map terrain layers must be BitmapMaterials"),Layer.Texture);
				return 0;
			}
			INT T = Sample(Bitmap,Mod);
			if( T == INDEX_NONE )
				return 0;
			if( Combined != INDEX_NONE )
			{
				// The combined weight map holds the layer weights in its R, G, B and A channels.
				static const TCHAR* Channels[] = { TEXT("r"), TEXT("g"), TEXT("b"), TEXT("a") };
				Emit(TEXT("\tr%i.rgb += r%i.rgb * r%i.%s;\n"),C,T,Combined,Channels[i]);
			}
			else
			{
				INT W = Sample(Layer.AlphaWeight,FGLSLModifierInfo());
				if( W == INDEX_NONE )
					return 0;
				Emit(TEXT("\tr%i.rgb += clamp(r%i.rgb * r%i, 0.0, 1.0) * r%i.rgb;\n"),C,T,L,W);
			}
		}
		if( Combined != INDEX_NONE )
			Emit(TEXT("\tr%i.rgb = clamp(r%i.rgb * r%i, 0.0, 1.0);\n"),C,C,L);
		else
			Emit(TEXT("\tr%i.rgb = clamp(r%i.rgb, 0.0, 1.0);\n"),C,C);
		Output(C);
		return 1;
	}

	// How projectors fade with a factor, which depends on the framebuffer blend.
	void Attenuate(INT C,BYTE Blending,INT Factor,const TCHAR* Channel)
	{
		if( Blending == PB_Add )
			Emit(TEXT("\tr%i.rgb *= r%i.%s;\n"),C,Factor,Channel);
		else if( Blending == PB_AlphaBlend )
			Emit(TEXT("\tr%i.a *= r%i.%s;\n"),C,Factor,Channel);
		else
			Emit(TEXT("\tr%i.rgb = mix(vec3(0.498), r%i.rgb, r%i.%s);\n"),C,C,Factor,Channel);
	}

	UBOOL Projector(UProjectorMaterial* Projector,const FGLSLModifierInfo& InMod)
	{
		BYTE		Blending	= Projector->FrameBufferBlending;
		UShader*	BaseShader	= Cast<UShader>(Projector->BaseMaterial);
		UTexture*	BaseTexture	= Cast<UTexture>(Projector->BaseMaterial);
		UMaterial*	BaseDiffuse	= Projector->BaseMaterial;
		UMaterial*	BaseOpacity	= NULL;
		if( BaseTexture && (BaseTexture->bMasked || BaseTexture->bAlphaTexture) )
			BaseOpacity = BaseTexture;
		else if( BaseShader )
		{
			BaseDiffuse = BaseShader->Diffuse;
			BaseOpacity = BaseShader->Opacity;
		}
		UBOOL UseBase = Projector->BaseMaterialBlending != PB_None && BaseDiffuse;
		K(Blending);
		K(Projector->bStaticProjector);

		// Static projectors carry projected coordinates in stream 0 and the base UVs in stream 1.
		FGLSLModifierInfo ProjectedMod, BaseMod = InMod;
		UBitmapMaterial* ProjectedBitmap = CheckMaterial<UBitmapMaterial,MT_BitmapMaterial>(Time,Projector->Projected,&ProjectedMod);
		if( Projector->bStaticProjector )
		{
			ProjectedMod.SetSource(TCS_Stream0,ProjectedMod.Matrix,TCN_3DCoords,1);
			BaseMod.ModifyTextureTransforms = 1;
			BaseMod.TexCoordSource = TCS_Stream1;
		}
		else
			ProjectedMod.SetSource(TCS_WorldCoords,Projector->Matrix * ProjectedMod.Matrix,TCN_3DCoords,Projector->bProjected);

		INT C = ProjectedBitmap ? Sample(ProjectedBitmap,ProjectedMod) : Combined(Projector->Projected,ProjectedMod);
		if( C == INDEX_NONE )
			return 0;

		K(UseBase);
		if( UseBase )
		{
			INT B = Combined(BaseDiffuse,BaseMod);
			if( B == INDEX_NONE )
				return 0;
			if( Projector->BaseMaterialBlending == PB_AlphaBlend )
				Emit(TEXT("\tr%i.rgb = mix(r%i.rgb, r%i.rgb, r%i.a);\n"),C,B,C,C);
			else
				Emit(TEXT("\tr%i.rgb = clamp(r%i.rgb * r%i.rgb * 2.0, 0.0, 1.0);\n"),C,C,B);
		}

		INT Vertex = NewTemp();
		Emit(TEXT("\tvec4 r%i = vDiffuse;\n"),Vertex);

		if( Projector->bStaticProjector )
		{
			UBOOL InStage = !UseBase && ProjectedBitmap;
			K(InStage);
			K(Projector->bGradient || !Projector->bProjectOnBackfaces);
			if( InStage )
				Attenuate(C,Blending,Vertex,TEXT("a"));
			if( BaseOpacity && !OpacityAttenuation(C,Blending,BaseOpacity,BaseMod) )
				return 0;
			if( !InStage && (Projector->bGradient || !Projector->bProjectOnBackfaces) )
				Attenuate(C,Blending,Vertex,TEXT("a"));
		}
		else
		{
			K(Projector->bGradient);
			if( Projector->bGradient && Projector->Gradient )
			{
				FGLSLModifierInfo GradientMod;
				GradientMod.SetSource(TCS_WorldCoords,Projector->GradientMatrix,TCN_3DCoords);
				INT G = Sample(Projector->Gradient,GradientMod);
				if( G == INDEX_NONE )
					return 0;
				Attenuate(C,Blending,G,TEXT("a"));
			}
			if( Projector->bProjectOnAlpha && BaseOpacity && !OpacityAttenuation(C,Blending,BaseOpacity,InMod) )
				return 0;
			K(Projector->bProjectOnBackfaces);
			if( !Projector->bProjectOnBackfaces )
			{
				// Fades surfaces facing away from the projector, which D3D9Drv looks up in a generated cube map.
				FCoords Axes = Projector->Matrix.Coords();
				FMatrix NormalMatrix = FMatrix::Identity;
				FVector Z = -Axes.ZAxis.SafeNormal();
				NormalMatrix.M[0][0] = Z.X;
				NormalMatrix.M[0][1] = Z.Y;
				NormalMatrix.M[0][2] = Z.Z;
				INT Slot = AddMatrix(NormalMatrix);
				if( Slot == INDEX_NONE )
					return 0;
				INT F = NewTemp();
				Emit(TEXT("\tvec4 r%i = vec4(max(dot(normalize(vWorldNormal), m%i[0].xyz), 0.0));\n"),F,Slot);
				Attenuate(C,Blending,F,TEXT("a"));
			}
		}

		State.TwoSided	= Projector->bTwoSided;
		State.ZWrite	= 0;
		if( Blending == PB_Add )
			SetBlend(GB_One,GB_One,FOG_Black);
		else if( Blending == PB_AlphaBlend )
			SetBlend(GB_SrcAlpha,GB_OneMinusSrcAlpha,FOG_Normal);
		else
			SetBlend(GB_DstColor,GB_SrcColor,FOG_Grey);
		Output(C);
		return 1;
	}

	UBOOL OpacityAttenuation(INT C,BYTE Blending,UMaterial* BaseOpacity,const FGLSLModifierInfo& Mod)
	{
		INT O = Combined(BaseOpacity,Mod);
		if( O == INDEX_NONE )
			return 0;
		Attenuate(C,Blending,O,TEXT("a"));
		return 1;
	}

	UBOOL LightingOnly()
	{
		INT C = NewTemp();
		Emit(TEXT("\tvec4 r%i = vec4(1.0);\n"),C);
		if( ApplyLighting(C,1,S.Lightmap != NULL) == INDEX_NONE )
			return 0;
		Output(C);
		return 1;
	}

	UBOOL Compile(UMaterial* Material)
	{
		FGLSLModifierInfo	Mod;
		UShader*			Shader;
		UTerrainMaterial*	Terrain;
		UParticleMaterial*	Particle;
		UProjectorMaterial*	Projector;

		if( S.LightingOnly )
			return LightingOnly();
		Beam = IsLightBeam(Material);
		Heat = S.HeatKinds ? HeatKind(*S.HeatKinds,Material) : HEAT_None;
		UMaterial* Base = NULL;
		if( (Shader = CheckMaterial<UShader,MT_Shader>(Time,Material,&Mod)) != NULL
		||	(Base = CheckMaterial<UCombiner,MT_Combiner>(Time,Material,&Mod)) != NULL
		||	(Base = CheckMaterial<UConstantMaterial,MT_ConstantMaterial>(Time,Material,&Mod)) != NULL
		||	(Base = CheckMaterial<UBitmapMaterial,MT_BitmapMaterial>(Time,Material,&Mod)) != NULL )
		{
			if( !(Shader ? this->Shader(Shader,Mod) : Simple(Base,Mod)) )
				return 0;
			// Leaves and other cutouts, not particles, projectors or terrain layers. Reflective films such as
			// puddles lie on the floor, their own depth would be a step that ambient occlusion and contact shadows outline.
			State.DepthPass = !State.Beam && !State.Reflectivity && State.AlphaTest && !State.ZWrite && State.ZTest && State.DstBlend == GB_OneMinusSrcAlpha;
			return 1;
		}
		if( (Terrain = CheckMaterial<UTerrainMaterial,MT_TerrainMaterial>(Time,Material,&Mod)) != NULL )
			return this->Terrain(Terrain);
		if( (Particle = CheckMaterial<UParticleMaterial,MT_ParticleMaterial>(Time,Material,&Mod)) != NULL )
			return this->Particle(Particle);
		if( (Projector = CheckMaterial<UProjectorMaterial,MT_ProjectorMaterial>(Time,Material,&Mod)) != NULL )
			return this->Projector(Projector,Mod);
		Fail(TEXT("Unsupported material"),Material);
		return 0;
	}

	// Uniform declarations depend on what the walk used, so they go in front of the body.
	FString Declarations()
	{
		FString Result;
		for( INT i=0; i<State.NumTextures; i++ )
			Result += FString::Printf(Cube[i] ? TEXT("uniform samplerCube s%i;\n") : TEXT("uniform sampler2D s%i;\n"),i);
		for( INT i=0; i<State.NumMatrices; i++ )
			Result += FString::Printf(TEXT("uniform mat4 m%i;\n"),i);
		for( INT i=0; i<State.NumConstants; i++ )
			Result += FString::Printf(TEXT("uniform vec4 c%i;\n"),i);
		return Result;
	}
};


#define GLSL_SCENE_BLOCK \
	"layout(std140) uniform Scene\n" \
	"{\n" \
	"	mat4 WorldToCamera;\n" \
	"	mat4 CameraToScreen;\n" \
	"	vec4 ClipAdjust;\n" \
	"	vec4 Fog;\n" \
	"	vec4 FogColor;\n" \
	"	vec4 Ambient;\n" \
	"	vec4 Options;\n" \
	"	vec4 FogUp;\n" \
	"	vec4 LightPosition[8];\n" \
	"	vec4 LightDirection[8];\n" \
	"	vec4 LightColor[8];\n" \
	"	vec4 LightParams[8];\n" \
	"	mat4 PrevWorldToScreen;\n" \
	"};\n"

const ANSICHAR* GLSLVertexShader =
	GLSL_SCENE_BLOCK
	"uniform mat4 LocalToWorld;\n"
	"uniform mat3 NormalToWorld;\n"
	"in vec4 aPosition;\n"
	"in vec3 aNormal;\n"
	"in vec4 aDiffuse;\n"
	"in vec4 aSpecular;\n"
	"in vec4 aTexCoord0, aTexCoord1, aTexCoord2, aTexCoord3, aTexCoord4, aTexCoord5, aTexCoord6, aTexCoord7;\n"
	"out vec3 vWorldPos;\n"
	"out vec3 vRestPos;\n"
	"out vec3 vWorldNormal;\n"
	"out vec3 vCameraPos;\n"
	"out vec4 vDiffuse;\n"
	"out vec4 vSpecular;\n"
	"out vec4 vTexCoord0, vTexCoord2, vTexCoord3, vTexCoord4, vTexCoord5, vTexCoord6, vTexCoord7;\n"
	// The lightmap coordinate, an edge pixel must not leave the surface's atlas rectangle.
	"centroid out vec4 vTexCoord1;\n"
	// Where the vertex is on screen and was the frame before, without the jitter, for a temporal upscaler.
	"#ifdef VELOCITY\n"
	"uniform mat4 PrevLocalToWorld;\n"
	"out vec4 vClip, vPrevClip;\n"
	"#endif\n"
	"#ifdef INSTANCED\n"
	"in vec4 aInstance0, aInstance1, aInstance2, aInstance3;\n"
	"uniform mat4 WorldToLightmap;\n"
	"uniform vec4 InstanceRange;\n"
	"uniform vec4 Wind;\n"
	"out vec2 vFade;\n"
	"vec3 Rotate(vec3 V)\n"
	"{\n"
	"	return V + 2.0 * cross(aInstance1.xyz, cross(aInstance1.xyz, V) + aInstance1.w * V);\n"
	"}\n"
	"#endif\n"
	"void main()\n"
	"{\n"
	"#ifdef INSTANCED\n"
	// X is how much of the instance is left toward its far end, Y how much has arrived at the near end
	// of the range. The fragment shader dithers both, which keeps depth writes and needs no sorting.
	"	vec3 Base = (LocalToWorld * vec4(aInstance0.xyz, 1.0)).xyz;\n"
	"	float Distance = length((WorldToCamera * vec4(Base, 1.0)).xyz);\n"
	"	float Gone = clamp((aInstance0.w - Distance) / max(aInstance0.w - aInstance2.w, 1.0), 0.0, 1.0);\n"
	"	vFade.x = min(Gone, clamp((InstanceRange.y - Distance) / InstanceRange.z, 0.0, 1.0));\n"
	"	vFade.y = InstanceRange.x > 0.0 ? clamp((Distance - InstanceRange.x) / InstanceRange.w + 1.0, 0.0, 1.0) : 1.0;\n"
	"	vec3 Offset = Rotate(aPosition.xyz * aInstance2.xyz);\n"
	"	vec3 Normal = Rotate(aNormal / aInstance2.xyz);\n"
	"	vec3 Rest = Base + mat3(LocalToWorld) * Offset;\n"
	"	float Strength = length(Wind.xy);\n"
	"	if (Strength > 0.0)\n"
	"	{\n"
	"		vec3 Dir = vec3(Wind.xy / Strength, 0.0);\n"
	"		vec3 Up = Rotate(vec3(0.0, 0.0, 1.0));\n"
	"		float Along = dot(Base.xy, Dir.xy);\n"
	"		float Across = dot(Base.xy, vec2(-Dir.y, Dir.x));\n"
	"		float Plant = fract(52.9829189 * fract(dot(Base.xy, vec2(0.06711056, 0.00583715))));\n"
	// Two gust fronts that travel downwind read at the root so a plant moves as one, the plant's own sway and
	// its leaves' flutter. Every time factor is a multiple of 1/1024, the period the device wraps the time at.
	// As triangle waves with their corners smoothed, cheaper than sines and they repeat exactly every whole phase.
	"		vec4 W = abs(fract(vec4(\n"
	"			Along / 3000.0 + Across / 9000.0 - Wind.z * 0.125,\n"
	"			Along / 1100.0 - Across / 2600.0 - Wind.z * 0.3125,\n"
	"			Plant + Wind.z * 0.75,\n"
	"			Plant + dot(aPosition.xyz, vec3(0.013, 0.017, 0.011)) + Wind.z * 2.5)) * 2.0 - 1.0);\n"
	"		W = W * W * (3.0 - 2.0 * W);\n"
	"		float Gust = W.x * (0.4 + 0.6 * W.y);\n"
	"		float Tall = aPosition.z * aInstance2.z;\n"
	// The angle grows with height, which curves the plant. Leaning each vertex from the point of the stem below
	// it instead of turning the whole plant about its root keeps the blades of a wide clump at their length.
	"		float Angle = Strength * aPosition.z * abs(Wind.w) * (0.25 + Gust + 0.2 * (W.z - 0.5));\n"
	"		Offset += (Dir * sin(Angle) + Up * (cos(Angle) - 1.0)) * Tall;\n"
	"		Normal += (Dir * dot(Normal, Up) - Up * dot(Normal, Dir)) * (2.0 * Angle);\n"
	// The colour is how open to the sky a vertex is, so the outer leaves flutter and the inside holds still.
	// One direction for every vertex, along the normal the two sides of a twig would move apart and it would swell.
	"		Offset += vec3(-Dir.y, Dir.x, 0.35) * (step(0.0, Wind.w) * (W.w - 0.5) * Strength * 0.1 * Tall * (0.3 + Gust) * smoothstep(0.55, 0.9, aDiffuse.r));\n"
	"	}\n"
	"	vec4 WorldPos = vec4(Base + mat3(LocalToWorld) * Offset, 1.0);\n"
	"	vec4 Diffuse = aInstance3 * aDiffuse;\n"
	"#else\n"
	"	vec4 WorldPos = LocalToWorld * vec4(aPosition.xyz, 1.0);\n"
	"	vec3 Normal = aNormal;\n"
	"	vec4 Diffuse = aDiffuse;\n"
	"#endif\n"
	"	vec4 CameraPos = WorldToCamera * WorldPos;\n"
	"	vec4 P = CameraToScreen * CameraPos;\n"
	"#ifdef VELOCITY\n"
	"	vClip = P;\n"
	// Plants stand still, what sways in the wind is not followed.
	"#ifdef INSTANCED\n"
	"	vPrevClip = PrevWorldToScreen * WorldPos;\n"
	"#else\n"
	"	vPrevClip = PrevWorldToScreen * (PrevLocalToWorld * vec4(aPosition.xyz, 1.0));\n"
	"#endif\n"
	"#endif\n"
	// D3D depth runs from 0 to 1, D3D pixel centres sit on integer coordinates and
	// render targets are flipped so they are stored top down like in D3D.
	"	P.y *= ClipAdjust.x;\n"
	"	P.xy += ClipAdjust.zw * P.w;\n"
	"	P.z = 2.0 * P.z - P.w;\n"
	"#ifdef INSTANCED\n"
	// Instances outside the range fold into one point and cost no pixels.
	"	if (min(vFade.x, vFade.y) <= 0.0)\n"
	"		P = vec4(2.0, 2.0, 2.0, 1.0);\n"
	"#endif\n"
	"	gl_Position = P;\n"
	"	gl_PointSize = 1.0;\n"
	"	vWorldPos = WorldPos.xyz;\n"
	// Where the vertex is without wind, for what has to stay on a surface that sways.
	"#ifdef INSTANCED\n"
	"	vRestPos = Rest;\n"
	"#else\n"
	"	vRestPos = WorldPos.xyz;\n"
	"#endif\n"
	"	vWorldNormal = NormalToWorld * Normal;\n"
	"	vCameraPos = CameraPos.xyz;\n"
	"	vDiffuse = Diffuse.bgra;\n"
	"	vSpecular = aSpecular.bgra;\n"
	"	vTexCoord0 = aTexCoord0; vTexCoord1 = aTexCoord1; vTexCoord2 = aTexCoord2; vTexCoord3 = aTexCoord3;\n"
	"#ifdef INSTANCED\n"
	// Read where the plant stands at rest, or the light baked on the ground would crawl over the swaying leaves.
	"	vTexCoord1 = WorldToLightmap * vec4(Rest, 1.0);\n"
	"#endif\n"
	"	vTexCoord4 = aTexCoord4; vTexCoord5 = aTexCoord5; vTexCoord6 = aTexCoord6; vTexCoord7 = aTexCoord7;\n"
	"}\n";

const ANSICHAR* GLSLFragmentPrologue =
	"#version 300 es\n"
	// For the sample masks of the foliage fade and the alpha coverage, WebGL 2 lacks it. Vulkan's GLSL, which
	// MetalDrv translates through, has the mask but no gl_NumSamples, the device sets SampleCount instead.
	"#ifdef GL_OES_sample_variables\n"
	"#extension GL_OES_sample_variables : enable\n"
	"#ifdef VULKAN\n"
	"#define NUM_SAMPLES int(SampleCount)\n"
	"#else\n"
	"#define NUM_SAMPLES gl_NumSamples\n"
	"#endif\n"
	"#endif\n"
	"precision highp float;\n"
	"#if defined(GL_OES_sample_variables) && defined(VULKAN)\n"
	"uniform float SampleCount;\n"
	"#endif\n"
	GLSL_SCENE_BLOCK
	"in vec3 vWorldPos;\n"
	"in vec3 vRestPos;\n"
	"in vec3 vWorldNormal;\n"
	"in vec3 vCameraPos;\n"
	"in vec4 vDiffuse;\n"
	"in vec4 vSpecular;\n"
	"in vec4 vTexCoord0, vTexCoord2, vTexCoord3, vTexCoord4, vTexCoord5, vTexCoord6, vTexCoord7;\n"
	"centroid in vec4 vTexCoord1;\n"
	"uniform float AlphaRef;\n"
	"layout(location = 0) out vec4 FragColor;\n"
	// What the env map added and how reflective the surface is, the screen space reflections replace it.
	"layout(location = 1) out vec4 Reflection;\n"
	// The surface colour before lighting, which the global illumination tints the bounced light with.
	"layout(location = 2) out vec4 Albedo;\n"
	// How far the surface moved on screen since the frame before, in texture coordinates, with 1 in W where it is known.
	"#ifdef VELOCITY\n"
	"in vec4 vClip, vPrevClip;\n"
	"layout(location = 3) out vec4 Velocity;\n"
	"#endif\n"
	// FDynamicLight::SampleIntensity per pixel. Light types: 0 sunlight, 1 cylinder,
	// 2 non incidence, 3 quadratic non incidence, 4 point, 5 spot.
	"float SampleIntensity(int i, vec3 P, vec3 N)\n"
	"{\n"
	"	float Type = LightParams[i].x;\n"
	"	if (Type < 0.5)\n"
	"	{\n"
	"		float D = dot(LightDirection[i].xyz, N);\n"
	"		return D < 0.0 ? -2.0 * D : 0.0;\n"
	"	}\n"
	"	vec3 V = LightPosition[i].xyz - P;\n"
	"	float R = LightPosition[i].w;\n"
	"	float D2 = dot(V, V);\n"
	"	float D = sqrt(D2);\n"
	"	if (Type < 1.5)\n"
	"		return D < R ? max(0.0, 1.0 - dot(V.xy, V.xy) / (R * R)) * 2.0 : 0.0;\n"
	"	float VN = dot(V, N);\n"
	// Per vertex these lights blend out between vertices. Per pixel they would end in a hard line
	// where the surface turns away and at the radius, so both ends fade.
	"	float Soft = smoothstep(0.0, 0.1, VN / max(D, 0.0001)) * (1.0 - smoothstep(0.8, 1.0, D / R));\n"
	"	if (Type < 2.5)\n"
	"		return sqrt(max(1.02 - D / R, 0.0)) * 2.0 * Soft;\n"
	"	if (Type < 3.5)\n"
	"		return max(1.02 - D2 / (R * R), 0.0) * 2.0 * Soft;\n"
	"	if (VN <= 0.0 || D > R)\n"
	"		return 0.0;\n"
	"	float A = D / R;\n"
	"	float Attenuation = (2.0 * A * A * A - 3.0 * A * A + 1.0) * VN / max(D, 0.0001) * 2.0;\n"
	"	if (Type < 4.5)\n"
	"		return Attenuation;\n"
	"	float Sine = LightParams[i].y;\n"
	"	float RSine = 1.0 / max(1.0 - Sine, 0.0001);\n"
	"	float VDotV = -dot(V, LightDirection[i].xyz);\n"
	"	if (VDotV > 0.0 && VDotV * VDotV > Sine * Sine * D2)\n"
	"	{\n"
	"		float S = VDotV * RSine / D - Sine * RSine;\n"
	"		return S * S * Attenuation;\n"
	"	}\n"
	"	return 0.0;\n"
	"}\n"
	// What D3D's lit diffuse colour would be: static vertex lighting as emissive plus
	// dynamic lights scaled by the specular stream, or the vertex colour when unlit.
	"vec4 Lighting()\n"
	"{\n"
	"	if (Options.x < 0.5)\n"
	"		return vDiffuse;\n"
	"	vec4 Material = Options.y > 0.5 ? vSpecular : vec4(1.0);\n"
	"	vec3 N = vWorldNormal;\n"
	"	float Length = dot(N, N);\n"
	"	N = Length > 0.0 ? N * inversesqrt(Length) : N;\n"
	"	vec3 Light = Ambient.rgb;\n"
	"	int Count = int(Ambient.w);\n"
	"	for (int i = 0; i < 8; i++)\n"
	"	{\n"
	"		if (i >= Count)\n"
	"			break;\n"
	"		Light += LightColor[i].rgb * SampleIntensity(i, vWorldPos, N);\n"
	"	}\n"
	"	vec3 Emissive = Options.y > 0.5 ? vDiffuse.rgb : vec3(0.0);\n"
	"	return clamp(vec4(Emissive + Light * Material.rgb, Material.a), 0.0, 1.0);\n"
	"}\n"
	"vec3 CameraReflection()\n"
	"{\n"
	"	vec3 N = normalize(mat3(WorldToCamera) * vWorldNormal);\n"
	"	vec3 E = -normalize(vCameraPos);\n"
	"	return 2.0 * dot(E, N) * N - E;\n"
	"}\n"
	// The cubemap holds the surroundings as seen from its capture point Probe[0], so the reflected ray
	// is cut at the box Probe[1] to Probe[2] around that point and the cube looked up toward the hit.
	"uniform vec3 Probe[3];\n"
	"vec3 ProbeReflection()\n"
	"{\n"
	"	vec3 R = CameraReflection() * mat3(WorldToCamera);\n"
	"	vec3 P = vWorldPos;\n"
	// The faces keep their distance from pixels near or past them, a pixel on a face would see only that
	// spot of it and the projection would smear there.
	"	vec3 Side = step(0.0, R);\n"
	"	vec3 Face = mix(min(Probe[1], P - 256.0), max(Probe[2], P + 256.0), Side);\n"
	"	vec3 T = (Face - P) / ((Side * 2.0 - 1.0) * max(abs(R), vec3(1e-5)));\n"
	"	return mat3(WorldToCamera) * (P + R * min(min(T.x, T.y), T.z) - Probe[0]);\n"
	"}\n"
	GLSL_FOG_AMOUNT
	"vec3 ApplyFog(vec3 Color, vec3 Target)\n"
	"{\n"
	"	return mix(Color, Target, FogAt(vCameraPos, FogUp.xyz, Fog));\n"
	"}\n";

FGLSLLight GLSLLight(FDynamicLight* Light,FLOAT Scale,const FSphere& LitSphere)
{
	BYTE	Effect = Light->Actor ? Light->Actor->LightEffect : LE_None;
	FLOAT	Type;
	if( Effect == LE_Sunlight )
		Type = 0.f;
	else if( Effect == LE_QuadraticNonIncidence || LitSphere.W == -1.f )
		Type = 3.f;
	else if( Effect == LE_Cylinder )
		Type = 1.f;
	else if( Effect == LE_NonIncidence )
		Type = 2.f;
	else if( Effect == LE_Spotlight || Effect == LE_StaticSpot )
		Type = 5.f;
	else
		Type = 4.f;

	FLOAT		Brightness = Light->Alpha * Scale * (Effect == LE_Negative ? -1.f : 1.f);
	FGLSLLight	Out;
	Out.Position	= FPlane(Light->Position,Light->Radius);
	Out.Direction	= FPlane(Light->Direction,0.f);
	Out.Color		= FPlane(Light->Color.X * Brightness,Light->Color.Y * Brightness,Light->Color.Z * Brightness,0.f);
	Out.Params		= FPlane(Type,Light->Actor ? 1.f - Light->Actor->LightCone / 256.f : 0.f,0.f,0.f);
	return Out;
}

void FGLSLMaterialState::Reset()
{
	NumTextures			= 0;
	NumMatrices			= 0;
	NumConstants		= 0;
	GlobalColorConstant	= INDEX_NONE;
	SrcBlend			= GB_One;
	DstBlend			= GB_Zero;
	AlphaTest			= 0;
	AlphaRef			= 0.f;
	ZWrite				= 1;
	ZTest				= 1;
	TwoSided			= 0;
	Beam				= 0;
	Heat				= 0;
	DepthPass			= 0;
	Reflectivity		= 0;
}

INT GLSLCompileMaterial(FGLSLMaterialHost& Host,const FGLSLMaterialInput& Input,UMaterial* Material,FGLSLMaterialState& State,TArray<BYTE>& Key,FString* ErrorString,UMaterial** ErrorMaterial)
{
	State.Reset();
	FGLSLMaterialCompiler Compiler(Host,Input,State,Key,NULL,ErrorString,ErrorMaterial);
	if( !Compiler.Compile(Material) )
		return 0;
	Compiler.K(State.NumTextures);
	Compiler.K(State.NumMatrices);
	Compiler.K(State.NumConstants);
	Compiler.K(Input.Instanced);
	return Compiler.KeyNum;
}

FString GLSLFragmentSource(FGLSLMaterialHost& Host,const FGLSLMaterialInput& Input,UMaterial* Material,FGLSLMaterialState& State)
{
	// A new structure, walk again and write the code this time.
	FString Body;
	TArray<BYTE> Unused;
	State.Reset();
	FGLSLMaterialCompiler Writer(Host,Input,State,Unused,&Body,NULL,NULL);
	Writer.Compile(Material);

	// Two detail levels that hand over keep exactly one of them per sample. Each multisample gets its own
	// threshold, which the resolve averages into a smooth fade. With a single sample the noise is new
	// every frame instead, so the eye does the averaging. A hash, as gradient noise shifted per frame keeps a visible pattern.
	const TCHAR* Fade = Input.Instanced ? TEXT("in vec2 vFade;\n") : TEXT("");
	const TCHAR* Dissolve = Input.Instanced
		? TEXT("\tfloat Samples = 1.0;\n")
		  TEXT("#ifdef NUM_SAMPLES\n")
		  TEXT("\tSamples = float(max(NUM_SAMPLES, 1));\n")
		  TEXT("#endif\n")
		  TEXT("\tuvec3 At = uvec3(gl_FragCoord.xy, Samples > 1.0 ? 0.0 : Options.w);\n")
		  TEXT("\tuint H = At.x * 1973u + At.y * 9277u + At.z * 26699u;\n")
		  TEXT("\tH = (H ^ (H >> 16)) * 0x7feb352du;\n")
		  TEXT("\tH = (H ^ (H >> 15)) * 0x846ca68bu;\n")
		  TEXT("\tfloat Dither = float(H ^ (H >> 16)) / 4294967296.0;\n")
		  TEXT("\tint Mask = 0;\n")
		  TEXT("\tfor (int i = 0; i < int(Samples); i++)\n")
		  TEXT("\t{\n")
		  TEXT("\t\tfloat T = fract(Dither + float(i) / Samples);\n")
		  TEXT("\t\tif (vFade.x > T && vFade.y >= 1.0 - T) Mask |= 1 << i;\n")
		  TEXT("\t}\n")
		  TEXT("\tif (Mask == 0) discard;\n")
		  TEXT("#ifdef NUM_SAMPLES\n")
		  TEXT("\tgl_SampleMask[0] = Mask;\n")
		  TEXT("#endif\n")
		: TEXT("");
	const TCHAR* Velocity =
		TEXT("#ifdef VELOCITY\n")
		TEXT("\tVelocity = vPrevClip.w > 0.0 ? vec4((vPrevClip.xy / vPrevClip.w - vClip.xy / vClip.w) * 0.5, 0.0, 1.0) : vec4(0.0);\n")
		TEXT("#endif\n");
	FString Fragment = FString(GLSLFragmentPrologue) + Fade + Writer.Declarations() + TEXT("void main()\n{\n") + Dissolve + Body + Velocity + TEXT("}\n");
	return Fragment;
}
