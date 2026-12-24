// Conservative eligibility gate for manual vertex upload reuse (FC3 experiment).
// Trusted compiler input only; this is NOT a SPIR-V validator. Unknown operations,
// capabilities, pointer flows or writes fall back to the ordinary copy path.
// Opcode metadata: Khronos SPIR-V-Headers core grammar (MIT), see thirdparty/spirv-headers.
#pragma once
#include <cstdint>
#include <span>
#include <cstring>
#include <vector>

namespace rex::x360 {
inline bool ManualSsboReadOnly(std::span<const uint32_t> w) {
  if (w.size()<5 || w[0]!=0x07230203 || w[1]>0x00010500 || !w[3] || w[3]>1000000 || w[4] || w.back()!=0x00010038) return false;
  const uint32_t bound=w[3];
  std::vector<uint32_t> types(bound), producers(bound), storage(bound,~0u), members(bound), sets(bound,~0u), bindings(bound,~0u);
  std::vector<bool> readonly(bound), ptr(bound);
  std::vector<std::pair<uint32_t,uint32_t>> readonly_members;
  bool logical=false, vertex=false, glsl=false, manual=false;
  for (size_t at=5;at<w.size();) {
    const uint32_t n=w[at]>>16, op=w[at]&65535;
    if (!n || n>w.size()-at) return false;
    const uint32_t* a=w.data()+at;
    bool typed=false;
    switch(op) {
    case 1: typed = true; break;  // OpUndef
    case 3: typed = false; break;  // OpSource
    case 5: typed = false; break;  // OpName
    case 6: typed = false; break;  // OpMemberName
    case 11: typed = false; break;  // OpExtInstImport
    case 12: typed = true; break;  // OpExtInst
    case 14: typed = false; break;  // OpMemoryModel
    case 15: typed = false; break;  // OpEntryPoint
    case 16: typed = false; break;  // OpExecutionMode
    case 17: typed = false; break;  // OpCapability
    case 19: typed = false; break;  // OpTypeVoid
    case 20: typed = false; break;  // OpTypeBool
    case 21: typed = false; break;  // OpTypeInt
    case 22: typed = false; break;  // OpTypeFloat
    case 23: typed = false; break;  // OpTypeVector
    case 25: typed = false; break;  // OpTypeImage
    case 26: typed = false; break;  // OpTypeSampler
    case 27: typed = false; break;  // OpTypeSampledImage
    case 28: typed = false; break;  // OpTypeArray
    case 29: typed = false; break;  // OpTypeRuntimeArray
    case 30: typed = false; break;  // OpTypeStruct
    case 32: typed = false; break;  // OpTypePointer
    case 33: typed = false; break;  // OpTypeFunction
    case 41: typed = true; break;  // OpConstantTrue
    case 42: typed = true; break;  // OpConstantFalse
    case 43: typed = true; break;  // OpConstant
    case 44: typed = true; break;  // OpConstantComposite
    case 46: typed = true; break;  // OpConstantNull
    case 50: typed = true; break;  // OpSpecConstant
    case 52: typed = true; break;  // OpSpecConstantOp
    case 54: typed = true; break;  // OpFunction
    case 56: typed = false; break;  // OpFunctionEnd
    case 59: typed = true; break;  // OpVariable
    case 61: typed = true; break;  // OpLoad
    case 62: typed = false; break;  // OpStore
    case 65: typed = true; break;  // OpAccessChain
    case 71: typed = false; break;  // OpDecorate
    case 72: typed = false; break;  // OpMemberDecorate
    case 79: typed = true; break;  // OpVectorShuffle
    case 80: typed = true; break;  // OpCompositeConstruct
    case 81: typed = true; break;  // OpCompositeExtract
    case 82: typed = true; break;  // OpCompositeInsert
    case 83: typed = true; break;  // OpCopyObject
    case 86: typed = true; break;  // OpSampledImage
    case 87: typed = true; break;  // OpImageSampleImplicitLod
    case 88: typed = true; break;  // OpImageSampleExplicitLod
    case 103: typed = true; break;  // OpImageQuerySizeLod
    case 109: typed = true; break;  // OpConvertFToU
    case 110: typed = true; break;  // OpConvertFToS
    case 111: typed = true; break;  // OpConvertSToF
    case 112: typed = true; break;  // OpConvertUToF
    case 124: typed = true; break;  // OpBitcast
    case 127: typed = true; break;  // OpFNegate
    case 128: typed = true; break;  // OpIAdd
    case 129: typed = true; break;  // OpFAdd
    case 130: typed = true; break;  // OpISub
    case 131: typed = true; break;  // OpFSub
    case 132: typed = true; break;  // OpIMul
    case 133: typed = true; break;  // OpFMul
    case 136: typed = true; break;  // OpFDiv
    case 142: typed = true; break;  // OpVectorTimesScalar
    case 148: typed = true; break;  // OpDot
    case 156: typed = true; break;  // OpIsNan
    case 157: typed = true; break;  // OpIsInf
    case 166: typed = true; break;  // OpLogicalOr
    case 168: typed = true; break;  // OpLogicalNot
    case 169: typed = true; break;  // OpSelect
    case 170: typed = true; break;  // OpIEqual
    case 171: typed = true; break;  // OpINotEqual
    case 172: typed = true; break;  // OpUGreaterThan
    case 176: typed = true; break;  // OpULessThan
    case 177: typed = true; break;  // OpSLessThan
    case 178: typed = true; break;  // OpULessThanEqual
    case 180: typed = true; break;  // OpFOrdEqual
    case 182: typed = true; break;  // OpFOrdNotEqual
    case 183: typed = true; break;  // OpFUnordNotEqual
    case 184: typed = true; break;  // OpFOrdLessThan
    case 185: typed = true; break;  // OpFUnordLessThan
    case 186: typed = true; break;  // OpFOrdGreaterThan
    case 188: typed = true; break;  // OpFOrdLessThanEqual
    case 189: typed = true; break;  // OpFUnordLessThanEqual
    case 190: typed = true; break;  // OpFOrdGreaterThanEqual
    case 194: typed = true; break;  // OpShiftRightLogical
    case 195: typed = true; break;  // OpShiftRightArithmetic
    case 196: typed = true; break;  // OpShiftLeftLogical
    case 199: typed = true; break;  // OpBitwiseAnd
    case 245: typed = true; break;  // OpPhi
    case 246: typed = false; break;  // OpLoopMerge
    case 247: typed = false; break;  // OpSelectionMerge
    case 248: typed = false; break;  // OpLabel
    case 249: typed = false; break;  // OpBranch
    case 250: typed = false; break;  // OpBranchConditional
    case 251: typed = false; break;  // OpSwitch
    case 252: typed = false; break;  // OpKill
    case 253: typed = false; break;  // OpReturn
      default:return false;
    }
    if (typed) {
      if(n<3 || a[1]>=bound || !a[2] || a[2]>=bound) return false;
      types[a[2]]=a[1]; producers[a[2]]=op;
    }
    if(op==14) { if(n!=3 || a[1]!=0 || a[2]!=1) return false; logical=true; }
    if(op==15) { if(n<4 || a[1]!=0) return false; vertex=true; }
    if(op==17 && (n!=2 || (a[1]!=1 && a[1]!=50))) return false;
    if(op==11) {
      if(n!=6 || std::memcmp(a+2,"GLSL.std.450",13)!=0) return false;
      glsl=true;
    }
    if(op==30) { if(n<2 || a[1]>=bound) return false; members[a[1]]=n-2; }
    if(op==32) {
      if(n!=4 || a[1]>=bound || a[3]>=bound) return false;
      if(a[2]!=0 && a[2]!=1 && a[2]!=2 && a[2]!=3 && a[2]!=7 && a[2]!=12) return false;
      ptr[a[1]]=true;storage[a[1]]=a[2];types[a[1]]=a[3];
    }
    if(op==71) {
      if(n<3 || a[1]>=bound) return false;
      if(a[2]==24) readonly[a[1]]=true;
      if(a[2]==34 || a[2]==33) {
        if(n!=4) return false;
        (a[2]==34?sets:bindings)[a[1]]=a[3];
      }
      if(a[2]==3) return false; // legacy BufferBlock: not part of this validated package
    }
    if(op==72) {
      if(n<4 || a[1]>=bound) return false;
      if(a[3]==24) readonly_members.emplace_back(a[1],a[2]);
    }
    at+=n;
  }
  if(!logical || !vertex) return false;
  // Only variables and access chains may produce pointers. No indirect pointer flow.
  for(uint32_t id=1;id<bound;++id)
    if(producers[id] && ptr[types[id]] && producers[id]!=59 && producers[id]!=65) return false;
  for(size_t at=5;at<w.size();) {
    const uint32_t n=w[at]>>16,op=w[at]&65535;const uint32_t* a=w.data()+at;
    if(op==59) {
      if(n<4 || !ptr[a[1]] || storage[a[1]]!=a[3]) return false;
      if(a[3]==12) {
        const uint32_t base=types[a[1]];
        bool ro=readonly[a[2]] || readonly[base];
        if(!ro && members[base]) {
          ro=true;
          for(uint32_t m=0;m<members[base];++m) {
            bool found=false;
            for(auto [id,member]:readonly_members) if(id==base && member==m) found=true;
            if(!found) {ro=false;break;}
          }
        }
        if(!ro || sets[a[2]]!=5 || bindings[a[2]]>3) return false;
        manual=true;
      }
    }
    if(op==62) {
      if(n<3 || a[1]>=bound || !ptr[types[a[1]]]) return false;
      const uint32_t s=storage[types[a[1]]];if(s!=3 && s!=7) return false;
    }
    if(op==12) {
      if(n<5 || !glsl) return false;
      for(uint32_t j=5;j<n;++j) if(a[j]>=bound || ptr[types[a[j]]]) return false;
    }
    at+=n;
  }
  return manual;
}
} // namespace rex::x360
