# NativeAOT reflection metadata blob (`EmbeddedMetadata`) — parser spec

Target: PE image from .NET 7–10 ILCompiler (`PublishAot`). Verified against dotnet/runtime
source **and** byte-checked against a real .NET 8 `win-x64` NativeAOT exe built locally
(blob 488,405 B untrimmed / 125,680 B trimmed; RTR v9.1; 6 scopes).

## 1. Constants and location
| Item | Value |
|---|---|
| Blob signature `MetadataSignature` | `0xDEADDFFD` (LE `FD DF AD DE`) — identical in .NET 7, 8, 9, 10, main |
| Module header `ReadyToRunHeader` | `0x00525452` (LE `52 54 52 00` = `"RTR\0"`) |
| Blob section id | **313** = `300 + ReflectionMapBlob.EmbeddedMetadata(13)` |
| Handle tag bits | 8 for .NET ≤9 (24-bit offset); **7 for .NET 10** (25-bit offset) |
| Metadata header size | variable: 4 B signature + 1..5 B count + N×(1..5) B handles |

No export points at the metadata: the only PE export is `DotNetRuntimeDebugHeader`
(export count = 1, verified). The blob is reached via the module header, in `.rdata` on Windows.
```c
struct ReadyToRunHeader {     // 16 bytes, 4-byte aligned, at "__ReadyToRunHeader"
  uint32_t Signature;         // 0x00525452
  uint16_t MajorVersion;      // 9=.NET8, 10=.NET9, 16=.NET10  (observed 9.1 for .NET 8)
  uint16_t MinorVersion;      // 0 (observed 1)
  uint32_t Flags;             // 0
  uint16_t NumberOfSections;
  uint8_t  EntrySize;         // 8 + 2*sizeof(void*) => 24 on x64, 16 on x86
  uint8_t  EntryType;         // 1
  /* ReadyToRunSection entries start at offset 16 */
};
struct ReadyToRunSection {    // EntrySize bytes
  uint32_t Id;                // 313 for EmbeddedMetadata
  uint32_t Flags;             // bit0 = HasEndPointer
  void*    Start;             // VA (image base + RVA)
  void*    EndOrSize;         // VA of node+size when Flags&1, else 0
};
```
Steps: parse PE → sections; scan `.rdata` for `52 54 52 00` with `Flags==0 && EntryType==1 &&
EntrySize in {16,24} && 1<=NumberOfSections<400`; take entry `Id==313`; map `Start` VA→file
offset. Fallback: byte-scan for `FD DF AD DE` **only in a non-executable section** — the
constant also occurs as a `cmp` immediate in `.managed` code (seen at file offset 0xc7695).

## 2. Blob header (no version field)
```c
struct MetadataHeader {       // blob offset 0
  uint32_t Signature;         // 0xDEADDFFD
  ScopeDefinitionHandleCollection ScopeDefinitions;   // inline, see §3
};
```
There is **no format-version field**. Infer the version from `ReadyToRunHeader.MajorVersion`
or by trying tagBits 8 then 7.

## 3. Primitives
Compressed unsigned int — every integer and count; **not** ULEB128:
```c
uint32 dec_u(off) {                       // 1..5 bytes
  b0 = buf[off];
  if (!(b0&1)) return b0>>1;                                    // 1B,  7 bits
  if (!(b0&2)) return (b0>>2)|(buf[off+1]<<6);                  // 2B, 14 bits
  if (!(b0&4)) return (b0>>3)|(buf[off+1]<<5)|(buf[off+2]<<13); // 3B, 21 bits
  if (!(b0&8)) return (b0>>4)|(buf[off+1]<<4)|(buf[off+2]<<12)|(buf[off+3]<<20);
  if (!(b0&16)) return u32_le(off+1);                           // 5B
  error;
}
```
**Handle** (record reference, 1..5 B), two on-wire forms: a field typed with one record kind
stores a **bare offset** (value *is* the offset); a polymorphic field (`BaseType`,
`ParentScopeOrNamespace`, interfaces) stores `value = (offset << tagBits) | kind`, so
`kind = value & ((1<<tagBits)-1)`, `offset = value >> tagBits`; `offset==0` = null.
**String**: `dec_u` byte length, then that many UTF-8 bytes — **no NUL terminator**.
**Collection**: `dec_u` count, then `count` handles. **Byte array**: `dec_u` count + raw
bytes. No padding or alignment anywhere.

`HandleType`: `ConstantStringValue=0x1A, CustomAttribute=0x21, Event=0x22, Field=0x23,
GenericParameter=0x26, Method=0x28, MethodSignature=0x2B, NamespaceDefinition=0x2F,
NamespaceReference=0x30, Parameter=0x31, Property=0x33, QualifiedMethod=0x36,
ScopeDefinition=0x38, TypeDefinition=0x3A, TypeReference=0x3D, TypeSpecification=0x3E`.

## 4. Record layouts (exact serialized order — positional schema)
`u`=`dec_u`, `S`=string handle (0x1A), `h`=typed handle, `H`=polymorphic handle,
`C(x)`=collection of x, `bytes`=`dec_u`+raw.
```c
struct ConstantStringValue { u len; byte utf8[len]; };            // 0x1A
struct ScopeDefinition {                    // 0x38 — one per contributing assembly
  u Flags; S Name; u HashAlgorithm;         // Name = assembly simple name
  u MajorVersion; u MinorVersion; u BuildNumber; u RevisionNumber;   // ushort values
  bytes PublicKey; S Culture;
  h RootNamespaceDefinition;                // 0x2F
  H EntryPoint;                             // 0x36 QualifiedMethod
  h GlobalModuleType;                       // 0x3A
  C(CustomAttribute) CustomAttributes;
  S ModuleName; bytes Mvid;                 // Mvid = 16 bytes
  C(CustomAttribute) ModuleCustomAttributes;
};

struct NamespaceDefinition {                // 0x2F
  H ParentScopeOrNamespace;                 // 0x2F nested ns, 0x38 at root
  S Name;                                   // "" for root, else one segment
  C(TypeDefinition) TypeDefinitions;
  C(TypeForwarder) TypeForwarders;
  C(NamespaceDefinition) NamespaceDefinitions;   // children
};

struct TypeDefinition {                     // 0x3A
  u Flags;                                  // System.Reflection.TypeAttributes
  H BaseType;                               // 0x3A/0x3D/0x3E, 0 = none
  h NamespaceDefinition;                    // 0x2F -> namespace + owning assembly
  S Name;                                   // simple name; generics keep `1 suffix
  u Size; u PackingSize;                    // compressed, NOT fixed u32/u16
  h EnclosingType;                          // 0x3A if nested else 0
  C(TypeDefinition) NestedTypes;
  C(Method) Methods;  C(Field) Fields;
  C(Property) Properties; C(Event) Events;
  C(GenericParameter) GenericParameters;
  C(handle) Interfaces;                     // polymorphic
  C(CustomAttribute) CustomAttributes;
};

struct Method { u Flags; u ImplFlags; S Name; h Signature;
  C(Parameter) Parameters; C(GenericParameter) GenericParameters;
  C(CustomAttribute) CustomAttributes; };                        // 0x28

struct Field { u Flags; S Name; h Signature; H DefaultValue; u Offset;
  C(CustomAttribute) CustomAttributes; };                        // 0x23
```
`Method.Name`/`Field.Name` are simple names only (`.ctor`, `get_X`, `s_field`); signatures
are separate records and are not needed to rebuild member names.

## 5. Pseudocode: type name → members
```
parse_pe(); rtr = find_rtr_header(); blob = section(rtr, 313)
n = dec_u(4); scopes = [read_scope(dec_u()) for _ in range(n)]     # bare offsets

def walk_ns(off, prefix, scope, out):
    ns = read_namespace(off)
    full = prefix + "." + ns.Name if (prefix and ns.Name) else (ns.Name or prefix)
    for t in ns.TypeDefinitions:
        ty = read_type(t)
        name = ty.Name if not ty.EnclosingType else outer_name(ty) + "+" + ty.Name
        out.append({"namespace": full, "name": name, "scope": scope,
                    "methods": [s(m.Name) for m in ty.Methods],
                    "fields":  [s(f.Name) for f in ty.Fields]})
    for c in ns.NamespaceDefinitions: walk_ns(c, full, scope, out)  # cycle-guard offsets
for sc in scopes: walk_ns(sc.RootNamespaceDefinition, "", sc, types)
# assembly of a type: walk ParentScopeOrNamespace upward until kind == 0x38
# lookup: full == "ns.name", or "ns.outer+inner" for nested types
```
Real check (.NET 8, untrimmed): scope `aottest` → namespace `ProbeTypes` → `Widget` with
methods `DoOne`,`DoTwo`,`.ctor` and fields `Alpha`,`Beta`; `Gizmo` with `Spin`, field
`Gamma` — reconstructed from bytes alone.

## 6. Quirks
* **No string heap, no interning table.** `MetadataWriter` builds a record graph and the writer
  unifies structurally equal vertices (`Section.Place`/`_unifier`), so identical
  `ConstantStringValue` records are stored once and referenced by offset.
* Field order is mandatory; the schema is positional. `Size`/`PackingSize` are compressed
  uints despite `uint`/`ushort` in the schema.
* `IlcTrimMetadata` default **true** does *not* suppress the blob — it prunes content:
  488,405 B untrimmed vs 125,680 B trimmed, same 6 scopes, same section 313. Types/members
  not retained for reflection are simply absent.
* .NET 10 widened offsets 24→25 bits (tag bits 8→7); signature unchanged. A .NET 10 blob
  with offsets ≥2^24 misparses under the .NET 9 rule. .NET 10 also moved attribute/constant
  payloads to sequential blobs (dotnet/runtime#136357); the name/member records above are
  unaffected, attribute *values* are out of scope.
* Nested types hang off `EnclosingType`/`NestedTypes`; full name `Outer+Inner`, namespace is
  the outer type's. Root namespace has `Name == ""` and its parent is the scope; children
  hold one segment each, so a full namespace is the path joined with `.`.

## 7. Not established
* **.NET 10 bytes not verified first-hand** — only SDK 8.0.202 is installed here. `tagBits=7`
  comes from source (`Handle <<25`, mask `0x01FFFFFF`) plus a third-party parser validated on
  .NET 10 images. Settle it by building with a .NET 10 SDK and checking that a class's
  `baseType` resolves to `System.Object`.
* Whether a *typed* handle is ever written tagged (`(offset<<tagBits)|kind`) instead of a
  bare offset. All observed typed fields were bare. Defensive rule: if `value >> tagBits` is
  out of range but `value` is in range, treat as bare.
* Custom-attribute/default-value payloads and the .NET 10 "sequential blob" layout;
  `TypeReference`/`TypeSpecification` resolution for external/instantiated types (records
  `0x2B`, `0x24`, `0x3C` were skipped). RTR major/minor for .NET 7 is unconfirmed — only 9.1
  (.NET 8) observed locally; 10.1 (.NET 9) and 16.0 (.NET 10) are third-party reports.
## 8. Sources
* `MetadataHeader.Signature = 0xDEADDFFD`, decode = u32 + `ScopeDefinitionHandleCollection`, no version field; same constant at `v7.0.0,v8.0.0,v9.0.0,v10.0.0,main`; `Handle` `type<<24`/`0x00FFFFFF` (v9) vs `type<<25`/`0x01FFFFFF` (v10, main) — https://raw.githubusercontent.com/dotnet/runtime/v10.0.0/src/coreclr/tools/Common/Internal/Metadata/NativeFormat/NativeMetadataReader.cs
* `MetadataHeader.Save` = `WriteUInt32(Signature)` + `Write(ScopeDefinitions)` — https://raw.githubusercontent.com/dotnet/runtime/v10.0.0/src/coreclr/tools/aot/ILCompiler.MetadataTransform/Internal/Metadata/NativeFormat/Writer/NativeMetadataWriter.cs
* Compressed-int scheme (2-bit markers, LE) — https://raw.githubusercontent.com/dotnet/runtime/v10.0.0/src/coreclr/tools/Common/Internal/NativeFormat/NativeFormatWriter.Primitives.cs and `.../NativeFormatReader.Primitives.cs`
* String = `dec_u` length + UTF-8, no NUL — https://raw.githubusercontent.com/dotnet/runtime/v10.0.0/src/coreclr/tools/Common/Internal/NativeFormat/NativeFormatReader.String.cs and `WriteString` in `.../NativeFormatWriter.cs`
* Record field order/types, `HandleType` numbering, collections = `dec_u` count + elements — https://raw.githubusercontent.com/dotnet/runtime/v10.0.0/src/coreclr/tools/Common/Internal/Metadata/NativeFormat/NativeFormatReaderGen.cs , `.../Generator/SchemaDef.cs` , `.../NativeFormatReaderCommonGen.cs`
* RTR fields/versions, `EntrySize = 8+2*ptr`, ids 300–399 reserved, `EmbeddedMetadata=13` — https://raw.githubusercontent.com/dotnet/runtime/v10.0.0/src/coreclr/tools/Common/Internal/Runtime/ModuleHeaders.cs and `.../Internal/Runtime/MetadataBlob.cs`
* Section id = `300 + blobId`; RTR placed in `.rdata`; entry = id/flags/ptr/size-ptr — https://raw.githubusercontent.com/dotnet/runtime/v10.0.0/src/coreclr/tools/aot/ILCompiler.Compiler/Compiler/MetadataManager.cs and `.../DependencyAnalysis/ReadyToRunHeaderNode.cs`
* Low-tag-bit handles, 8→7 tag bits, validation on .NET 9/10 images — https://raw.githubusercontent.com/Gladskih/binary101/main/analyzers/native-aot/native-format-reader.ts , `.../reflection-metadata.ts` , `.../native-format-schema.ts`
* Only export is `DotNetRuntimeDebugHeader`; blob starts with `0xDEADDFFD` — https://github.com/Gladskih/binary101/blob/main/docs/native-aot-metadata.md (also confirmed locally)
* .NET 10 sequential attribute/constant blobs — https://github.com/dotnet/runtime/pull/136357
### Local byte evidence (.NET 8, win-x64, RTR 9.1, EntrySize 24)
```
section 313 VA=0x140205680 -> file 0x19E080, blob 488405 B
0x00: FD DF AD DE 0C     signature, count = 6 scopes;  0x05: 10 = scope[0] bare offset
scope@0x10: flags=1 name="System.Console" module="System.Console.dll" ver=8.0.0.0
scopes: System.Console, System.Private.CoreLib, System.Private.Reflection.Execution,
        System.Private.TypeLoader, System.Private.StackTraceMetadata, aottest
String.baseType raw 0x0D5C3A -> tagBits=8: kind 0x3A off 0xD5C = "Object" OK
                                tagBits=7: off 0x1AB8 -> bad UTF-8       WRONG
```
