/* SPDX-License-Identifier: GPL-2.0-only */
#include <windows.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "virgl-tgsi.h"

enum { RegisterCount = 256, InterfaceCount = 32, SamplerCount = 16, Vertex = 0, Fragment = 1 };

struct Hlsl {
    char Text[32768] = {};
    size_t Length = 0;

    bool Append(const char *Format, ...)
    {
        va_list Args;
        va_start(Args, Format);
        int Written = vsnprintf(Text + Length, sizeof(Text) - Length, Format, Args);
        va_end(Args);
        if (Written < 0 || (size_t)Written >= sizeof(Text) - Length) return false;
        Length += Written;
        return true;
    }
};

static const char *Trim(const char *Text)
{
    while (isspace((unsigned char)*Text)) Text++;
    return Text;
}

static bool Register(const char *&Text, char *Expression, size_t Capacity, char *Mask, bool Dest)
{
    Text = Trim(Text);
    bool Negated = !Dest && *Text == '-';
    if (Negated) Text++;
    char File[8];
    unsigned Index;
    int Bytes = 0;
    char Indirect[64] = {};
    if (!Dest && sscanf(Text, "CONST[ADDR[%u].x]%n", &Index, &Bytes) == 1 && Bytes && Index < 4) {
        snprintf(Indirect, sizeof(Indirect), "min(asuint(addressRegs[%u].x),255u)", Index);
    } else {
        Bytes = 0;
        if (sscanf(Text, "%7[A-Z][%u]%n", File, &Index, &Bytes) != 2 ||
            !Bytes || Index >= RegisterCount) return false;
    }
    const char *Name = nullptr;
    if (Indirect[0]) Name = "constantRegs";
    else if (!strcmp(File, "OUT") && Index < InterfaceCount) Name = "outputRegs";
    else if (!strcmp(File, "TEMP")) Name = "tempRegs";
    else if (!strcmp(File, "ADDR") && Index < 4) Name = "addressRegs";
    else if (!Dest && !strcmp(File, "IN") && Index < InterfaceCount) Name = "inputRegs";
    else if (!Dest && !strcmp(File, "IMM")) Name = "immediateRegs";
    else if (!Dest && !strcmp(File, "CONST") && Index < GH_VIRGL_CONSTANTS) Name = "constantRegs";
    if (!Name) return false;

    Text += Bytes;
    size_t Count = 0;
    if (*Text == '.') {
        Text++;
        while (*Text && strchr("xyzw", *Text) && Count < 4) Mask[Count++] = *Text++;
        if (!Count) return false;
    }
    Mask[Count] = '\0';
    if (Dest) {
        for (size_t i = 1; i < Count; i++)
            if ((Mask[i - 1] == 'w') || (Mask[i] != 'w' && Mask[i - 1] >= Mask[i])) return false;
    } else if (Count && Count != 4) {
        return false;
    }
    if (!Indirect[0]) snprintf(Indirect, sizeof(Indirect), "%u", Index);
    int Length = snprintf(Expression, Capacity, "%s%s[%s]%s%s", Negated ? "-" : "", Name,
                          Indirect, Count ? "." : "", Mask);
    return Length > 0 && (size_t)Length < Capacity;
}

static bool Semantics(Hlsl &Out, const char *Attributes, UINT32 Stage, UINT32 Index, bool Input)
{
    static const struct { const char *Tgsi, *Hlsl; } Varyings[] = {
        {"GENERIC", "TEXCOORD"}, {"COLOR", "COLOR"},
    };
    Attributes = Trim(Attributes);
    if (Input && Stage == Vertex) return !*Attributes && Out.Append(":ATTR%u;", Index);
    if (*Attributes++ != ',') return false;
    Attributes = Trim(Attributes);
    unsigned Slot = 0;
    int Length = 0;
    char Semantic[16];
    if (sscanf(Attributes, "%15[A-Z]%n", Semantic, &Length) != 1) return false;
    Attributes += Length;
    if (*Attributes == '[') {
        if (sscanf(Attributes, "[%u]%n", &Slot, &Length) != 1 || Slot >= RegisterCount) return false;
        Attributes += Length;
    }
    const char *Interpolation = Trim(Attributes);
    const bool ColorInterpolation = !strcmp(Semantic, "COLOR") &&
                                    !strcmp(Interpolation, ", COLOR");
    if (*Interpolation && (!Input || (strcmp(Interpolation, ", PERSPECTIVE") &&
                                       !ColorInterpolation))) return false;
    if (!strcmp(Semantic, "POSITION") && ((Stage == Vertex && !Input) ||
                                        (Stage == Fragment && Input)))
        return Slot == 0 && Out.Append(":SV_Position;");
    if (!strcmp(Semantic, "COLOR") && Stage == Fragment && !Input)
        return Slot < 8 && Out.Append(":SV_Target%u;", Slot);
    for (const auto &Varying : Varyings) {
        if (!strcmp(Semantic, Varying.Tgsi)) return Out.Append(":%s%u;", Varying.Hlsl, Slot);
    }
    return false;
}

static bool Instruction(Hlsl &Body, const char *Line, UINT32 Stage, UINT32 &Textures, UINT32 &Branches, UINT32 &Loops)
{
    static const struct {
        const char *Opcode;
        UINT32 Sources;
        const char *Format;
    } Ops[] = {
        {"MOV", 1, "%s"},
        {"MOV_SAT", 1, "saturate(%s)"},
        {"UARL", 1, "%s"},
        {"UADD", 2, "asfloat(asuint(%s)+asuint(%s))"},
        {"USHR", 2, "asfloat(asuint(%s)>>(asuint(%s)&31u))"},
        {"SHL", 2, "asfloat(asuint(%s)<<(asuint(%s)&31u))"},
        {"USNE", 2, "asfloat((uint4)(asuint(%s)!=asuint(%s))*0xffffffffu)"},
        {"F2I", 1, "asfloat((int4)(%s))"},
        {"I2F", 1, "((float4)asint(%s))"},
        {"ADD", 2, "(%s+%s)"},
        {"MUL", 2, "(%s*%s)"},
        {"DIV", 2, "((%s)/(%s))"},
        {"FRC", 1, "frac(%s)"},
        {"FLR", 1, "floor(%s)"},
        {"CEIL", 1, "ceil(%s)"},
        {"EX2", 1, "exp2((%s).xxxx)"},
        {"LRP", 3, "tgsiLrp(%s,%s,%s)"},
        {"FSLT", 2, "asfloat((uint4)((%s)<(%s))*0xffffffffu)"},
        {"FSEQ", 2, "asfloat((uint4)((%s)==(%s))*0xffffffffu)"},
        {"FSNE", 2, "asfloat((uint4)((%s)!=(%s))*0xffffffffu)"},
        {"FSGE", 2, "asfloat((uint4)((%s)>=(%s))*0xffffffffu)"},
        {"USEQ", 2, "asfloat((uint4)(asuint(%s)==asuint(%s))*0xffffffffu)"},
        {"ISGE", 2, "asfloat((uint4)(asint(%s)>=asint(%s))*0xffffffffu)"},
        {"ISLT", 2, "asfloat((uint4)(asint(%s)<asint(%s))*0xffffffffu)"},
        {"AND", 2, "asfloat(asuint(%s)&asuint(%s))"},
        {"OR", 2, "asfloat(asuint(%s)|asuint(%s))"},
        {"NOT", 1, "asfloat(~asuint(%s))"},
        {"UCMP", 3, "tgsiSelect(%s,%s,%s)"},
        {"MAD", 3, "mad(%s,%s,%s)"},
        {"RSQ", 1, "rsqrt(%s)"},
        {"RCP", 1, "rcp(%s)"},
        {"MIN", 2, "min(%s,%s)"},
        {"MAX", 2, "max(%s,%s)"},
        {"DP3", 2, "float4(dot((%s).xyz,(%s).xyz),0,0,0).xxxx"},
        {"DP4", 2, "float4(dot(%s,%s),0,0,0).xxxx"},
    };
    char Opcode[16];
    int Bytes = 0;
    if (sscanf(Line, "%15[A-Z0-9]%n", Opcode, &Bytes) != 1) return false;
    if (!strcmp(Opcode, "MOV") && !strncmp(Line + Bytes, "_SAT", 4)) {
        strcpy(Opcode, "MOV_SAT");
        Bytes += 4;
    }
    Line = Trim(Line + Bytes);
    if (!strcmp(Opcode, "BGNLOOP")) {
        if (Loops >= 8 || (*Line && *Line != ':')) return false;
        const UINT32 Loop = Loops++;
        return Body.Append("[loop] for(uint loop%u=0;loop%u<65536u;loop%u++){\n", Loop, Loop, Loop);
    }
    if (!strcmp(Opcode, "ENDLOOP")) {
        if (!Loops || (*Line && *Line != ':')) return false;
        Loops--;
        return Body.Append("}\n");
    }
    if (!strcmp(Opcode, "BRK")) return Loops && !*Line && Body.Append("break;\n");
    if (!strcmp(Opcode, "UIF")) {
        char Argument[64], Swizzle[5];
        if (Branches == 32 || !Register(Line, Argument, sizeof(Argument), Swizzle, false)) return false;
        const char *Label = Trim(Line);
        if (*Label && *Label != ':') return false;
        Branches++;
        return Body.Append("if(asuint((%s).x)){\n", Argument);
    }
    if (!strcmp(Opcode, "ELSE") || !strcmp(Opcode, "ENDIF")) {
        if (!Branches || (*Line && *Line != ':')) return false;
        if (Opcode[1] == 'L') return Body.Append("}else{\n");
        Branches--;
        return Body.Append("}\n");
    }
    if (!strcmp(Opcode, "TEX") && Stage == Fragment) {
        char Dest[64], Mask[5], Coordinate[64], Swizzle[5];
        if (!Register(Line, Dest, sizeof(Dest), Mask, true)) return false;
        Line = Trim(Line);
        if (*Line++ != ',' || !Register(Line, Coordinate, sizeof(Coordinate), Swizzle, false))
            return false;
        unsigned Slot;
        Bytes = 0;
        if (sscanf(Trim(Line), ", SAMP[%u], 2D%n", &Slot, &Bytes) != 1 ||
            !Bytes || Slot >= SamplerCount || *Trim(Trim(Line) + Bytes)) return false;
        Textures |= 1u << Slot;
        return Body.Append("%s=tgsiSwizzle(texture%u.Sample(sampler%u,(%s).xy),swizzles[%u])%s%s;\n",
                           Dest, Slot, Slot, Coordinate, Slot, *Mask ? "." : "", Mask);
    }
    for (const auto &Op : Ops) {
        if (strcmp(Opcode, Op.Opcode)) continue;
        char Dest[64], Mask[5], Sources[3][64] = {};
        if (!Register(Line, Dest, sizeof(Dest), Mask, true)) return false;
        for (UINT32 i = 0; i < Op.Sources; i++) {
            Line = Trim(Line);
            if (*Line++ != ',') return false;
            char Swizzle[5];
            if (!Register(Line, Sources[i], sizeof(Sources[i]), Swizzle, false)) return false;
        }
        return !*Trim(Line) && Body.Append("%s=(", Dest) &&
               Body.Append(Op.Format, Sources[0], Sources[1], Sources[2]) &&
               Body.Append(")%s%s;\n", *Mask ? "." : "", Mask);
    }
    return false;
}

HRESULT GhCompileTgsi(const char *Text, UINT32 Bytes, UINT32 Stage, ID3DBlob **Code, UINT32 *Inputs,
                     UINT32 SignedInputs)
{
    if (Stage > Fragment || !Bytes || Bytes > 16384 || !memchr(Text, '\0', Bytes))
        return E_INVALIDARG;
    char Program[16384];
    memcpy(Program, Text, Bytes);

    Hlsl Fields[2], Body, Source;
    UINT32 InputMask = 0, OutputMask = 0, Textures = 0, Branches = 0, Loops = 0;
    int Position = -1;
    char *Save = nullptr;
    const char *Line = strtok_s(Program, "\r\n", &Save);
    if (!Line || strcmp(Trim(Line), Stage == Vertex ? "VERT" : "FRAG")) return E_INVALIDARG;
    bool Ended = false;
    while ((Line = strtok_s(nullptr, "\r\n", &Save))) {
        Line = Trim(Line);
        if (!*Line) continue;
        if (Ended) return E_INVALIDARG;
        if (Stage == Fragment && !strcmp(Line, "PROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1")) continue;
        char File[8];
        unsigned Index;
        int Length = 0;
        if (sscanf(Line, "DCL %7[A-Z][%u%n", File, &Index, &Length) == 2 && Length) {
            if (Index >= RegisterCount) return E_INVALIDARG;
            if (!strcmp(File, "TEMP") || !strcmp(File, "CONST")) {
                unsigned Last = Index;
                const char *Range = Line + Length;
                if (*Range == '.' && (sscanf(Range, "..%u]", &Last) != 1 ||
                                      Last >= RegisterCount || Last < Index)) return E_INVALIDARG;
                continue;
            }
            if (Line[Length] != ']') return E_INVALIDARG;
            if (!strcmp(File, "ADDR")) {
                if (Index >= 4) return E_INVALIDARG;
                continue;
            }
            const char *Attribute = Line + Length + 1;
            if (*Attribute == '.') {
                Attribute++;
                const char *Mask = Attribute;
                while (*Attribute && strchr("xyzw", *Attribute)) Attribute++;
                if (Mask == Attribute) return E_INVALIDARG;
            }
            if ((!strcmp(File, "SAMP") && !*Attribute) ||
                (!strcmp(File, "SVIEW") && !strcmp(Attribute, ", 2D, FLOAT"))) {
                if (Stage != Fragment || Index >= SamplerCount) return E_INVALIDARG;
                continue;
            }
            if (Index >= InterfaceCount) return E_INVALIDARG;
            bool Input = !strcmp(File, "IN");
            if (!Input && strcmp(File, "OUT")) return E_INVALIDARG;
            UINT32 &Mask = Input ? InputMask : OutputMask;
            Hlsl &Decl = Fields[Input ? 0 : 1];
            if (Mask & (1u << Index)) return E_INVALIDARG;
            Mask |= 1u << Index;
            const char *Type = "float4";
            if (Input && Stage == Vertex) {
                if (SignedInputs & (1u << Index)) Type = "int4";
            }
            if (!Decl.Append("%s v%u", Type, Index) || !Semantics(Decl, Attribute, Stage, Index, Input))
                return E_INVALIDARG;
            if (!Input && Stage == Vertex && strstr(Attribute, "POSITION")) Position = (int)Index;
        } else if (sscanf(Line, "IMM[%u]%n", &Index, &Length) == 1 && Length) {
            if (Index >= RegisterCount) return E_INVALIDARG;
            float Value[4];
            unsigned Bits[4];
            if (sscanf(Line + Length, " FLT32 { %f , %f , %f , %f }",
                       &Value[0], &Value[1], &Value[2], &Value[3]) == 4) {
                memcpy(Bits, Value, sizeof(Bits));
            } else if (sscanf(Line + Length, " UINT32 { %u , %u , %u , %u }",
                              &Bits[0], &Bits[1], &Bits[2], &Bits[3]) != 4) {
                return E_INVALIDARG;
            }
            if (!Body.Append("immediateRegs[%u]=asfloat(uint4(%uu,%uu,%uu,%uu));\n",
                             Index, Bits[0], Bits[1], Bits[2], Bits[3])) return E_OUTOFMEMORY;
        } else {
            if (sscanf(Line, "%u:%n", &Index, &Length) != 1 || !Length) return E_INVALIDARG;
            Line = Trim(Line + Length);
            Ended = !strcmp(Line, "END");
            if (!Ended && !Instruction(Body, Line, Stage, Textures, Branches, Loops)) {
                fprintf(stderr, "TGSI unsupported: %s\n", Line);
                return E_NOTIMPL;
            }
        }
    }
    if (!Ended || Branches || Loops || !OutputMask || (Stage == Vertex && Position < 0)) return E_INVALIDARG;
    if (Stage == Vertex && !Source.Append("cbuffer ViewportTransform:register(b2){float4 viewportAdjust;};\n"))
        return E_OUTOFMEMORY;
    if (InputMask && !Source.Append("struct Inputs {%s%s};\n",
            Stage == Fragment && !strstr(Fields[0].Text, ":SV_Position;") ? "float4 pos:SV_Position;" : "",
            Fields[0].Text)) return E_OUTOFMEMORY;
    for (UINT32 i = 0; i < SamplerCount; i++) {
        if ((Textures & (1u << i)) &&
            !Source.Append("Texture2D texture%u:register(t%u); SamplerState sampler%u:register(s%u);\n",
                           i, i, i, i)) return E_OUTOFMEMORY;
    }
    if (Textures &&
        !Source.Append("cbuffer TextureViews:register(b1){uint4 swizzles[16];};\n"
                       "float component(float4 c,uint i){return i<4?c[i]:(i==5?1.0:0.0);}\n"
                       "float4 tgsiSwizzle(float4 c,uint4 i){return float4(component(c,i.x),"
                       "component(c,i.y),component(c,i.z),component(c,i.w));}\n"))
        return E_OUTOFMEMORY;
    if (!Source.Append("float4 tgsiLrp(float4 a,float4 b,float4 c){return lerp(c,b,a);}\n"
                       "float4 tgsiSelect(float4 a,float4 b,float4 c){uint4 v=asuint(a);"
                       "return float4(v.x?b.x:c.x,v.y?b.y:c.y,v.z?b.z:c.z,v.w?b.w:c.w);}\n"
                       "cbuffer VirglConstants:register(b0){float4 constantRegs[256];};\nstruct Outputs {%s};\nOutputs main(%s) {\n"
                       "float4 inputRegs[32],outputRegs[32],tempRegs[256],immediateRegs[256],addressRegs[4];\n"
                       "Outputs result;\n", Fields[1].Text, InputMask ? "Inputs input" : ""))
        return E_OUTOFMEMORY;
    for (UINT32 i = 0; i < InterfaceCount; i++) {
        if ((InputMask & (1u << i)) && !Source.Append("inputRegs[%u]=float4(input.v%u);\n", i, i))
            return E_OUTOFMEMORY;
        if ((OutputMask & (1u << i)) && !Source.Append("outputRegs[%u]=0;\n", i))
            return E_OUTOFMEMORY;
    }
    if (Body.Length && !Source.Append("%s", Body.Text)) return E_OUTOFMEMORY;
    if (Position >= 0 && !Source.Append("outputRegs[%u].xy*=viewportAdjust.xy;\n"
                                       "outputRegs[%u].z=(outputRegs[%u].z+outputRegs[%u].w)*0.5;\n",
                                       Position, Position, Position, Position)) return E_OUTOFMEMORY;
    for (UINT32 i = 0; i < InterfaceCount; i++) {
        if ((OutputMask & (1u << i)) && !Source.Append("result.v%u=outputRegs[%u];\n", i, i))
            return E_OUTOFMEMORY;
    }
    if (!Source.Append("return result;\n}\n")) return E_OUTOFMEMORY;
    *Inputs = InputMask;
    ID3DBlob *Errors = nullptr;
    HRESULT Status = D3DCompile(Source.Text, Source.Length, nullptr, nullptr, nullptr, "main",
                      Stage == Vertex ? "vs_5_0" : "ps_5_0", D3DCOMPILE_ENABLE_STRICTNESS,
                      0, Code, &Errors);
    if (Errors) {
        if (FAILED(Status)) fprintf(stderr, "TGSI HLSL: %.*s\n", (int)Errors->GetBufferSize(), (const char *)Errors->GetBufferPointer());
        Errors->Release();
    }
    return Status;
}
