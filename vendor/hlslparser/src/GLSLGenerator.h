//=============================================================================
//
// Render/GLSLGenerator.h
//
// Created by Max McGuire (max@unknownworlds.com)
// Copyright (c) 2013, Unknown Worlds Entertainment, Inc.
//
//=============================================================================

#ifndef GLSL_GENERATOR_H
#define GLSL_GENERATOR_H

#include "CodeWriter.h"
#include "HLSLTree.h"

namespace M4
{

class GLSLGenerator
{

public:
    enum Target
    {
        Target_VertexShader,
        Target_FragmentShader,
    };

    enum Version
    {
        Version_110, // OpenGL 2.0
        Version_120, // OpenGL 2.1
        Version_140, // OpenGL 3.1
        Version_150, // OpenGL 3.2
        Version_330, // OpenGL 3.3
        Version_100_ES, // OpenGL ES 2.0
        Version_300_ES, // OpenGL ES 3.0
    };

    enum Flags
    {
        Flag_FlipPositionOutput = 1 << 0,
        Flag_EmulateConstantBuffer = 1 << 1,
        Flag_PackMatrixRowMajor = 1 << 2,
        Flag_LowerMatrixMultiplication = 1 << 3,
        Flag_AlternateNanPropagation = 1 << 4,
        /// GLSL 1.x / ES 1.00: sample the base level for tex2Dlod, tex2Dgrad and texCUBElod instead of
        /// requiring a texture LOD extension. Exact for textures without mipmaps.
        Flag_NoTextureLod = 1 << 5,
        /// GLSL ES 1.00: fail when ddx, ddy or fwidth are used instead of requiring
        /// GL_OES_standard_derivatives.
        Flag_NoDerivatives = 1 << 6,
        /// Targets without 3D textures: sampler3D is declared as sampler2D and tex3D/tex3Dlod sample
        /// a 2D atlas of the volume's slices instead, see Texture3DAtlas.
        Flag_Texture3DAtlas = 1 << 7,
    };

    /// Layout of the atlas used with Flag_Texture3DAtlas. Slice z of a VolumeSize^3 volume is the
    /// tile at column z % TileColumns, row z / TileColumns (in texture coordinate order). Each tile
    /// holds the slice with a one-texel border copied from the opposite edges, so bilinear filtering
    /// inside a tile wraps like GL_REPEAT. tex3D does two bilinear taps (the slices next to p.z) and
    /// interpolates between them, which matches trilinear filtering of the volume with GL_REPEAT.
    struct Texture3DAtlas
    {
        enum
        {
            VolumeSize = 32,
            TileColumns = 8,
            TileSize = VolumeSize + 2,
            Width = TileSize * TileColumns,
            Height = TileSize * (VolumeSize / TileColumns),
        };
    };

    struct Options
    {
        unsigned int flags;
        const char* constantBufferPrefix;

        Options()
        {
            flags = 0;
            constantBufferPrefix = "";
        }

        Options(unsigned int _flags)
        {
            flags = _flags;
            constantBufferPrefix = "";
        }
    };

    GLSLGenerator();
    
    bool Generate(HLSLTree* tree, Target target, Version versiom, const char* entryName, const Options& options = Options());
    const char* GetResult() const;

private:

    enum AttributeModifier
    {
        AttributeModifier_In,
        AttributeModifier_Out,
    };

    /// GLSL 1.10 and GLSL ES 1.00 only have square matrices.
    bool HasNonSquareMatrices() const { return m_version != Version_110 && m_version != Version_100_ES; }
    /// GLSL 1.10 and GLSL ES 1.00 have neither array constructors nor array initializers.
    bool HasArrayConstructors() const { return m_version != Version_110 && m_version != Version_100_ES; }

    /// The GLSL type name, with non-square matrices padded to square ones if the target lacks them.
    const char* GetTypeName(const HLSLType& type) const;
    void OutputPaddedMatrixOperand(HLSLExpression* expression, const HLSLType& type, int size);
    void OutputPaddedMatrixMultiply(HLSLExpression* argument[2], const HLSLType& type0, const HLSLType& type1,
                                    const HLSLType& resultType);
    void OutputPaddingTruncation(const HLSLType& type, int paddedSize);
    void OutputExtensions();
    void OutputExpressionList(HLSLExpression* expression, HLSLArgument* argument = NULL);
    void OutputExpression(HLSLExpression* expression, const HLSLType* dstType = NULL);
    void OutputIdentifier(const char* name);
    void OutputArguments(HLSLArgument* argument);
    
    /**
     * If the statements are part of a function, then returnType can be used to specify the type
     * that a return statement is expected to produce so that correct casts will be generated.
     */
    void OutputStatements(int indent, HLSLStatement* statement, const HLSLType* returnType = NULL);

    void OutputAttribute(const HLSLType& type, const char* semantic, AttributeModifier modifier);
    void OutputAttributes(HLSLFunction* entryFunction);
    void OutputEntryCaller(HLSLFunction* entryFunction);
    void OutputDeclaration(HLSLDeclaration* declaration, const bool skipAssignment);
	void OutputDeclarationType( const HLSLType& type );
	void OutputDeclarationBody( const HLSLType& type, const char* name );
    void OutputDeclaration(const HLSLType& type, const char* name);
    void OutputDeclarationAssignment(HLSLDeclaration* declaration);
    void OutputArrayElementAssignments(HLSLDeclaration* declaration);
    static int CountArrayElements(HLSLDeclaration* declaration);
    void OutputArrayInitializerList(const HLSLType& type, HLSLExpression* expression);
    void OutputCast(const HLSLType& type);

    void OutputSetOutAttribute(const char* semantic, const char* resultName);

    void LayoutBuffer(HLSLBuffer* buffer, unsigned int& offset);
    void LayoutBuffer(const HLSLType& type, unsigned int& offset);
    void LayoutBufferElement(const HLSLType& type, unsigned int& offset);
    void LayoutBufferAlign(const HLSLType& type, unsigned int& offset);

    HLSLBuffer* GetBufferAccessExpression(HLSLExpression* expression);
    void OutputBufferAccessExpression(HLSLBuffer* buffer, HLSLExpression* expression, const HLSLType& type, unsigned int postOffset);
    unsigned int OutputBufferAccessIndex(HLSLExpression* expression, unsigned int postOffset);

    void OutputBuffer(int indent, HLSLBuffer* buffer);

    HLSLFunction* FindFunction(HLSLRoot* root, const char* name);
    HLSLStruct* FindStruct(HLSLRoot* root, const char* name);

    void Error(const char* format, ...);

    /** GLSL contains some reserved words that don't exist in HLSL. This function will
     * sanitize those names. */
    const char* GetSafeIdentifierName(const char* name) const;

    /** Generates a name of the format "base+n" where n is an integer such that the name
     * isn't used in the syntax tree. */
    bool ChooseUniqueName(const char* base, char* dst, int dstLength) const;

    const char* GetBuiltInSemantic(const char* semantic, AttributeModifier modifier, int* outputIndex = 0);
    const char* GetAttribQualifier(AttributeModifier modifier);
    void CompleteConstructorArguments(HLSLExpression* expression, HLSLBaseType dstType);
    void OutputMatrixCtors();

private:

    static const int    s_numReservedWords = 10;
    static const char*  s_reservedWord[s_numReservedWords];

    CodeWriter          m_writer;

    HLSLTree*           m_tree;
    const char*         m_entryName;
    Target              m_target;
    Version             m_version;
    bool                m_versionLegacy;
    Options             m_options;

    bool                m_outputPosition;
    int                 m_outputTargets;

    const char*         m_outAttribPrefix;
    const char*         m_inAttribPrefix;

    char                m_matrixRowFunction[64];
    char                m_matrixCtorFunction[64];
    char                m_matrixMulFunction[64];
    char                m_clipFunction[64];
    char                m_tex2DlodFunction[64];
    char                m_tex2DbiasFunction[64];
    char                m_tex2DgradFunction[64];
    char                m_tex3DlodFunction[64];
    char                m_tex3DAtlasFunction[64];
    char                m_texCUBEbiasFunction[64];
    char                m_texCUBElodFunction[64];
    char                m_scalarSwizzle2Function[64];
    char                m_scalarSwizzle3Function[64];
    char                m_scalarSwizzle4Function[64];
    char                m_sinCosFunction[64];
    char                m_bvecTernary[64];
    char                m_modfFunction[64];
    char                m_roundFunction[64];
    char                m_acosFunction[64];
    char                m_asinFunction[64];
    char                m_altMultFunction[64];

    bool                m_error;

    char                m_reservedWord[s_numReservedWords][64];

    std::vector<matrixCtor> matrixCtors;
    std::map<matrixCtor,std::string> matrixCtorsId;
    std::vector<HLSLDeclaration*> globalVarsAssignments;

};

}

#endif
