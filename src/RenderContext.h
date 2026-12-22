#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include "Typedefs.h"

#include "DirectXTex.h"

enum class RenderAPI
{
	D3D12,
	Vulkan,
	OpenGL,
	Metal
};

class Window;

using PipelineHandle = int16;

static constexpr PipelineHandle InvalidPipelineHandle = -1;

enum class PipelineShaderStage
{
	Vertex,
	Pixel,
	Amplification,
	Mesh
};

struct PipelineEntryPoint
{
	std::string name;
	PipelineShaderStage stage;
};

struct Viewport
{
	uint x;
	uint y;
	uint width;
	uint height;
	float minDepth;
	float maxDepth;
};

struct ScissorRect
{
	uint x;
	uint y;
	uint width;
	uint height;
};

enum class PrimitiveTopology
{
	TriangleList,
	TriangleStrip,
	LineList,
	LineStrip,
	PointList
};

// Mirror D3D12 enhanced barrier enums exactly
enum class ResourceLayout : uint32_t
{
	Undefined = 0xffffffff,
	Common = 0,
	Present = 0,
	GenericRead = 1,
	RenderTarget = 2,
	UnorderedAccess = 3,
	DepthStencilWrite = 4,
	DepthStencilRead = 5,
	ShaderResource = 6,
	CopySource = 7,
	CopyDest = 8,
	ResolveSource = 9,
	ResolveDest = 10,
	ShadingRateSource = 11,
	VideoDecodeRead = 12,
	VideoDecodeWrite = 13,
	VideoProcessRead = 14,
	VideoProcessWrite = 15,
	VideoEncodeRead = 16,
	VideoEncodeWrite = 17,
	DirectQueueCommon = 18,
	DirectQueueGenericRead = 19,
	DirectQueueUnorderedAccess = 20,
	DirectQueueShaderResource = 21,
	DirectQueueCopySource = 22,
	DirectQueueCopyDest = 23,
	ComputeQueueCommon = 24,
	ComputeQueueGenericRead = 25,
	ComputeQueueUnorderedAccess = 26,
	ComputeQueueShaderResource = 27,
	ComputeQueueCopySource = 28,
	ComputeQueueCopyDest = 29,
	DirectQueueGenericReadComputeQueueAccessible = 31
};

enum class ResourceSync : uint32_t
{
	None = 0,
	All = 0x1,
	Draw = 0x2,
	IndexInput = 0x4,
	VertexShading = 0x8,
	PixelShading = 0x10,
	DepthStencil = 0x20,
	RenderTarget = 0x40,
	ComputeShading = 0x80,
	Raytracing = 0x100,
	Copy = 0x200,
	Resolve = 0x400,
	ExecuteIndirect = 0x800,
	Predication = 0x800,
	AllShading = 0x1000,
	NonPixelShading = 0x2000,
	EmitRaytracingAccelerationStructurePostbuildInfo = 0x4000,
	ClearUnorderedAccessView = 0x8000,
	VideoDecode = 0x100000,
	VideoProcess = 0x200000,
	VideoEncode = 0x400000,
	BuildRaytracingAccelerationStructure = 0x800000,
	CopyRaytracingAccelerationStructure = 0x1000000,
	Split = 0x80000000
};

enum class ResourceAccess : uint32_t
{
	Common = 0,
	VertexBuffer = 0x1,
	ConstantBuffer = 0x2,
	IndexBuffer = 0x4,
	RenderTarget = 0x8,
	UnorderedAccess = 0x10,
	DepthStencilWrite = 0x20,
	DepthStencilRead = 0x40,
	ShaderResource = 0x80,
	StreamOutput = 0x100,
	IndirectArgument = 0x200,
	Predication = 0x200,
	CopyDest = 0x400,
	CopySource = 0x800,
	ResolveDest = 0x1000,
	ResolveSource = 0x2000,
	RaytracingAccelerationStructureRead = 0x4000,
	RaytracingAccelerationStructureWrite = 0x8000,
	ShadingRateSource = 0x10000,
	VideoDecodeRead = 0x20000,
	VideoDecodeWrite = 0x40000,
	VideoProcessRead = 0x80000,
	VideoProcessWrite = 0x100000,
	VideoEncodeRead = 0x200000,
	VideoEncodeWrite = 0x400000,
	NoAccess = 0x80000000
};

using ResourceHandle = uint32_t;
static constexpr ResourceHandle InvalidResourceHandle = UINT32_MAX;

enum class ResourceViewType
{
	ShaderResource, // SRV
	UnorderedAccess, // UAV
	ConstantBuffer // CBV
};

// Mirrors DXGI_FORMAT numerically for the subset of formats currently needed.
enum class Format
{
	Unknown = 0,
	R32G32B32A32_FLOAT = 2,
	R16G16B16A16_FLOAT = 10,
	R32G32_UINT = 17,
	R16G16_FLOAT = 34,
	R8G8_UNORM = 49,
	R8G8B8A8_UNORM = 28,
	R8G8B8A8_UNORM_SRGB = 29,
	R10G10B10A2_UNORM = 24,
	R32_TYPELESS = 39,
	D32_FLOAT = 40,
	R32_FLOAT = 41,
	R32_UINT = 42,
	R24G8_TYPELESS = 44,
	D24_UNORM_S8_UINT = 45,
	R16_FLOAT = 54,
	R8_UNORM = 61,
	R8_UINT = 62, // shading rate images
	B8G8R8A8_UNORM = 87,
	BC7_UNORM = 98,
	BC7_UNORM_SRGB = 99
};

// Graphics pipeline state, translated to the backend's own pipeline description at creation.
enum class GraphicsPipelineType
{
	Vertex, // vertex and pixel shaders
	Mesh // amplification, mesh and pixel shaders
};

enum class FillMode
{
	Solid,
	Wireframe
};

enum class CullMode
{
	None,
	Front,
	Back
};

enum class CompareFunc
{
	Never,
	Less,
	Equal,
	LessEqual,
	Greater,
	NotEqual,
	GreaterEqual,
	Always
};

enum class StencilOp
{
	Keep,
	Zero,
	Replace,
	IncrementSaturate,
	DecrementSaturate,
	Invert,
	Increment,
	Decrement
};

enum class BlendFactor
{
	Zero,
	One,
	SrcColour,
	InvSrcColour,
	SrcAlpha,
	InvSrcAlpha,
	DestAlpha,
	InvDestAlpha,
	DestColour,
	InvDestColour,
	SrcAlphaSaturate,
	ConstantFactor,
	InvConstantFactor
};

enum class BlendOp
{
	Add,
	Subtract,
	ReverseSubtract,
	Min,
	Max
};

enum class ColourWriteMask : uint8_t
{
	None = 0,
	Red = 1 << 0,
	Green = 1 << 1,
	Blue = 1 << 2,
	Alpha = 1 << 3,
	All = Red | Green | Blue | Alpha
};

inline ColourWriteMask operator|(ColourWriteMask a, ColourWriteMask b)
{
	return static_cast<ColourWriteMask>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

enum class InputClassification
{
	PerVertex,
	PerInstance
};

struct InputElement
{
	const char *semanticName = nullptr;
	uint32_t semanticIndex = 0;
	Format format = Format::Unknown;
	uint32_t inputSlot = 0;
	uint32_t alignedByteOffset = 0;
	InputClassification classification = InputClassification::PerVertex;
	uint32_t instanceDataStepRate = 0;
};

struct RasterizerStateDesc
{
	FillMode fillMode = FillMode::Solid;
	CullMode cullMode = CullMode::Back;
	bool frontCounterClockwise = true;
	int32_t depthBias = 0;
	float depthBiasClamp = 0.0f;
	float slopeScaledDepthBias = 0.0f;
	bool depthClipEnable = true;
	bool multisampleEnable = false;
	bool antialiasedLineEnable = false;
};

struct RenderTargetBlendDesc
{
	bool blendEnable = false;
	BlendFactor srcBlend = BlendFactor::One;
	BlendFactor destBlend = BlendFactor::Zero;
	BlendOp blendOp = BlendOp::Add;
	BlendFactor srcBlendAlpha = BlendFactor::One;
	BlendFactor destBlendAlpha = BlendFactor::Zero;
	BlendOp blendOpAlpha = BlendOp::Add;
	ColourWriteMask writeMask = ColourWriteMask::All;
};

struct BlendStateDesc
{
	bool alphaToCoverageEnable = false;
	// Empty: renderTarget applies to every target. Otherwise one entry per target, in slot order.
	RenderTargetBlendDesc renderTarget;
	std::vector<RenderTargetBlendDesc> perTarget;

	static BlendStateDesc Opaque()
	{
		return BlendStateDesc{};
	}

	static BlendStateDesc AlphaBlend()
	{
		BlendStateDesc desc;
		desc.renderTarget.blendEnable = true;
		desc.renderTarget.srcBlend = BlendFactor::SrcAlpha;
		desc.renderTarget.destBlend = BlendFactor::InvSrcAlpha;
		return desc;
	}

	// Weighted blended OIT: additive accumulation in target 0, the product of (1 - alpha) in target 1's red channel.
	static BlendStateDesc WBOITBlend()
	{
		RenderTargetBlendDesc accum;
		accum.blendEnable = true;
		accum.destBlend = BlendFactor::One;
		accum.destBlendAlpha = BlendFactor::One;

		RenderTargetBlendDesc reveal;
		reveal.blendEnable = true;
		reveal.srcBlend = BlendFactor::Zero;
		reveal.destBlend = BlendFactor::SrcColour;
		reveal.srcBlendAlpha = BlendFactor::Zero;
		reveal.destBlendAlpha = BlendFactor::SrcAlpha;
		reveal.writeMask = ColourWriteMask::Red;

		BlendStateDesc desc;
		desc.perTarget = { accum, reveal };
		return desc;
	}
};

struct StencilOpDesc
{
	StencilOp failOp = StencilOp::Keep;
	StencilOp depthFailOp = StencilOp::Keep;
	StencilOp passOp = StencilOp::Keep;
	CompareFunc func = CompareFunc::Always;
};

struct DepthStencilStateDesc
{
	bool depthEnable = true;
	bool depthWrite = true;
	CompareFunc depthFunc = CompareFunc::Less;
	bool stencilEnable = false;
	uint8_t stencilReadMask = 0xFF;
	uint8_t stencilWriteMask = 0xFF;
	StencilOpDesc frontFace;
	StencilOpDesc backFace;

	static DepthStencilStateDesc ReversedZ()
	{
		DepthStencilStateDesc desc;
		desc.depthFunc = CompareFunc::Greater;
		return desc;
	}
};

struct GraphicsPipelineCreateInfo
{
	GraphicsPipelineType pipelineType = GraphicsPipelineType::Vertex;
	RasterizerStateDesc rasterizerState;
	DepthStencilStateDesc depthStencilState;
	BlendStateDesc blendState;
	// Vertex pipelines only.
	std::vector<InputElement> inputElements;
	std::vector<Format> renderTargetFormats;
	Format depthStencilFormat = Format::Unknown;
	PrimitiveTopology topology = PrimitiveTopology::TriangleList;
	uint32_t sampleCount = 1;
	uint32_t sampleQuality = 0;
};

struct GPUProfileScopeStats
{
	std::string name;
	float lastMs = 0.0f;
	float averageMs = 0.0f;
	float medianMs = 0.0f;
	float minMs = 0.0f;
	float maxMs = 0.0f;
	uint32_t sampleCount = 0;
};

enum class TextureDimension
{
	Texture1D,
	Texture2D,
	Texture3D,
	TextureCube
};

inline constexpr uint32_t kCubeFaceCount = 6;

struct TextureViewDesc
{
	Format format = Format::Unknown; // Unknown = the resource's own format
	ResourceViewType viewType = ResourceViewType::ShaderResource; // SRV or UAV
	TextureDimension dimension = TextureDimension::Texture2D;
	bool asArray = false; // Texture1D/Texture2D only: view as an array instead of a single slice
	uint32_t baseMip = 0; // SRV: most detailed mip. UAV: the mip slice
	uint32_t mipCount = 0; // SRV only (a UAV always covers exactly one mip). 0 = all from baseMip
	uint32_t firstSlice = 0; // First array slice; first W slice for a 3D texture; first face (multiple of 6) for a cube SRV
	uint32_t sliceCount = 0; // Slices covered. 0 = all from firstSlice. Ignored for non-array views and cube SRVs
};

enum class ResourceUsageFlags : uint32_t
{
	None = 0,
	RenderTarget = 1 << 0,
	DepthStencil = 1 << 1,
	UnorderedAccess = 1 << 2,
	// A buffer that holds an acceleration structure. Its shader resource view is an acceleration structure view.
	AccelerationStructure = 1 << 3,
};

inline ResourceUsageFlags operator|(ResourceUsageFlags a, ResourceUsageFlags b)
{
	return static_cast<ResourceUsageFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

struct ClearValue
{
	float colour[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	float depth = 0.0f;
};

struct TextureDesc
{
	TextureDimension dimension = TextureDimension::Texture2D;
	uint width = 1;
	uint height = 1;
	uint depthOrArraySize = 1;
	uint mipLevels = 1;
	Format format = Format::R8G8B8A8_UNORM;
	ResourceUsageFlags usageFlags = ResourceUsageFlags::None;
	ResourceLayout initialLayout = ResourceLayout::Undefined;
	// Optimized clear value for render target and depth stencil textures; clears are fastest with it.
	ClearValue clearValue;
	std::string debugName;
};

struct BufferDesc
{
	uint64_t sizeInBytes = 0;
	uint32_t structureByteStride = 0; // 0 = raw/typed buffer, non-zero = structured buffer
	ResourceUsageFlags usageFlags = ResourceUsageFlags::None;
	ResourceLayout initialLayout = ResourceLayout::Undefined;
	std::string debugName;
};

static constexpr uint32_t InvalidResourceDescriptorIndex = UINT32_MAX;

struct ResourceViewInfo
{
	ResourceHandle handle = InvalidResourceHandle;
	uint32_t descriptorIndex = InvalidResourceDescriptorIndex; // raw bindless descriptor-heap slot index
	uint64_t cpuDescriptorHandle = 0;
	uint64_t gpuDescriptorHandle = 0;
};

enum class ResourceKind : uint8_t
{
	Unknown,
	Texture,
	Buffer
};

struct Resource
{
	void *ptr = nullptr;
	ResourceKind kind = ResourceKind::Unknown;
	uint32_t mip = 0; // the mip a render target or depth stencil binds or clears
};

struct ResourceTransitionDesc
{
	ResourceHandle resource;
	uint subresource = UINT32_MAX; // a texture mip (every array slice and plane), or UINT32_MAX for all
	ResourceLayout layoutBefore;
	ResourceLayout layoutAfter;
	ResourceSync syncBefore;
	ResourceSync syncAfter;
	ResourceAccess accessBefore;
	ResourceAccess accessAfter;
};

// Snapshot of the enhanced-barrier state the context tracks for a resource.
struct ResourceState
{
	ResourceLayout layout = ResourceLayout::Undefined;
	ResourceSync sync = ResourceSync::None;
	ResourceAccess access = ResourceAccess::NoAccess;
};

// Hardware queues that commands can be recorded for. (The copy queue is used internally by
// BeginUpload/EndUpload and is not exposed for recording.)
enum class QueueType : uint8_t
{
	Graphics = 0,
	Compute = 1
};

inline constexpr uint32_t kQueueTypeCount = 2;

// A point on a queue's timeline: once the queue's fence reaches value, everything submitted to
// queue up to the submit that produced this point has finished.
struct QueueSyncPoint
{
	QueueType queue = QueueType::Graphics;
	uint64_t value = 0;
};

struct ResourceAllocationInfo
{
	uint64_t sizeInBytes = 0;
	uint64_t alignment = 0;
};

using MemoryHeapHandle = uint32_t;
static constexpr MemoryHeapHandle InvalidMemoryHeapHandle = UINT32_MAX;

struct TextureMipData
{
	const void *pixels = nullptr;
	uint32_t rowPitch = 0;
	uint32_t rowCount = 0; // for a 3D texture, this is rowsPerDepthSlice; total rows = rowCount * depth
	uint32_t depth = 1; // depth slices at this mip (Texture3D only; ignored otherwise)
};

using UploadBatchHandle = uint32_t;
static constexpr UploadBatchHandle InvalidUploadBatchHandle = UINT32_MAX;

// A texture made and filled on another thread (CreateDetachedTexture), which has no handle until AttachTexture.
class DetachedTexture
{
public:
	virtual ~DetachedTexture() = default;
};

using ShaderTableHandle = int16;
static constexpr ShaderTableHandle InvalidShaderTableHandle = -1;

using AccelerationStructureHandle = uint32_t;
static constexpr AccelerationStructureHandle InvalidAccelerationStructureHandle = UINT32_MAX;

using CommandSignatureHandle = int16;
static constexpr CommandSignatureHandle InvalidCommandSignatureHandle = -1;

struct RaytracingHitGroup
{
	std::string hitGroupExport;
	std::string closestHitExport;
	std::string anyHitExport; // empty = none
	std::string intersectionExport; // empty = triangles
};

struct RaytracingPipelineDesc
{
	std::vector<std::string> exports; // raygen/miss/closesthit entry names to export from the lib
	std::vector<RaytracingHitGroup> hitGroups;
	uint32_t maxPayloadSizeInBytes = 0;
	uint32_t maxAttributeSizeInBytes = 8;
	uint32_t maxTraceRecursionDepth = 1;
	std::vector<std::string>
			defines; // Slang preprocessor defines ("NAME" or "NAME=VALUE"); use them for shader permutations
	std::string profile = "lib_6_6"; // DXIL library target, "lib_6_9" for HitObject / MaybeReorderThread
	bool allowOpacityMicromaps = false;
	bool allowClusteredGeometry = false;
};

// DXR 1.2 shader execution reordering (HitObject and MaybeReorderThread in lib_6_9 shaders).
struct ShaderExecutionReorderingSupport
{
	bool supported = false;
	bool actuallyReorders = false; // false where MaybeReorderThread is a no-op
};

// GPU memory owned by the render context's allocator.
struct GPUMemoryUsage
{
	uint32_t blockCount = 0;      // heaps and committed resources created from the driver
	uint32_t allocationCount = 0; // resources placed in those blocks
	uint64_t blockBytes = 0;      // reserved from the driver
	uint64_t allocationBytes = 0; // of which in use by resources
};

// A memory segment group as the OS sees it.
struct GPUMemorySegment
{
	GPUMemoryUsage allocator;
	uint64_t usageBytes = 0;  // the whole process, including what the allocator does not own (swap chain, PSOs, ...)
	uint64_t budgetBytes = 0; // what the OS currently lets the process use before it starts paging
};

struct GPUMemoryStats
{
	bool unifiedMemory = false; // integrated GPU: everything lives in the local segment
	GPUMemorySegment local;     // video memory
	GPUMemorySegment nonLocal;  // system memory the GPU reaches over the bus
};

struct BLASGeometry
{
	ResourceHandle vertexBuffer = InvalidResourceHandle;
	uint64_t vertexBufferOffset = 0; // bytes; lets several BLASes share one vertex buffer
	uint32_t vertexCount = 0;
	uint32_t vertexStride = 0; // typically sizeof(InterleavedVertex); only the leading float3 position is read
	ResourceHandle indexBuffer = InvalidResourceHandle;
	uint64_t indexBufferOffset = 0; // bytes, must be a multiple of 4 (R32_UINT indices)
	uint32_t indexCount = 0;
	bool isOpaque = true;
	bool noDuplicateAnyHit = false; // one any-hit call per primitive per ray, for accumulating any-hit shaders
	// DXR 1.2 opacity micromaps (SupportsOpacityMicromaps): an int32 per triangle, an index into the array or
	// a special index (OpacityMicromapSpecialIndex). The array must outlive the BLAS. Invalid for none.
	AccelerationStructureHandle opacityMicromapArray = InvalidAccelerationStructureHandle;
	ResourceHandle opacityMicromapIndexBuffer = InvalidResourceHandle;
	uint64_t opacityMicromapIndexBufferOffset = 0; // bytes, a multiple of 4
};

// One opacity micromap of an array: 4^subdivisionLevel micro-triangles along the OC1 space-filling curve,
// with 1 bit (2 states) or 2 bits (4 states) each, starting byteOffset bytes into the array's data.
struct OpacityMicromap
{
	uint32_t byteOffset = 0;
	uint16_t subdivisionLevel = 0; // 0..12
	uint16_t states = 4; // 2 (transparent, opaque) or 4 (and unknown-transparent, unknown-opaque)
};

// Per-triangle micromap indices that stand for a whole triangle in one state, with no micromap.
enum OpacityMicromapSpecialIndex : int32_t
{
	OpacityMicromapFullyTransparent = -1,
	OpacityMicromapFullyOpaque = -2,
	OpacityMicromapFullyUnknownTransparent = -3,
	OpacityMicromapFullyUnknownOpaque = -4,
};

// TLASInstance::flags, the values of the matching D3D12_RAYTRACING_INSTANCE_FLAGS.
enum TLASInstanceFlags : uint32_t
{
	TLASInstanceFlagNone = 0,
	// The instance's opacity micromaps read in 2-state mode: unknown micro-triangles are taken as opaque or
	// transparent without running the any-hit shader, as RAY_FLAG_FORCE_OMM_2_STATE does for a whole ray.
	TLASInstanceFlagForceOpacityMicromap2State = 0x10,
};

struct TLASBuildSizes
{
	uint64_t resultBytes = 0;
	uint64_t scratchBytes = 0;
};

struct TLASInstance
{
	AccelerationStructureHandle blas = InvalidAccelerationStructureHandle;
	float transform[3][4] = {}; // row-major 3x4
	uint32_t instanceID = 0;
	uint32_t instanceMask = 0xFF;
	uint32_t hitGroupIndex = 0;
	uint32_t flags = TLASInstanceFlagNone; // TLASInstanceFlags
};

// A partitioned TLAS's capacities, fixed for its lifetime. Every instance has a slot below instanceCount, its
// InstanceIndex() in shaders, and belongs to one of partitionCount partitions or to the global partition.
struct PartitionedTLASDesc
{
	uint32_t instanceCount = 0;
	uint32_t partitionCount = 1; // at least one
	uint32_t maxInstancesPerPartition = 0;
	uint32_t maxInstancesInGlobalPartition = 0;
	bool preferFastBuild = false; // else fast trace
};

// PartitionedTLASInstance::partition of an instance in the global partition: one whose instances the PTLAS holds
// one by one rather than in a partition's BVH, for the few instances that would bloat a partition's bounds or that
// move all the time.
static constexpr uint32_t PartitionedTLASGlobalPartition = 0xFFFFFFFFu;

struct PartitionedTLASInstance
{
	AccelerationStructureHandle blas = InvalidAccelerationStructureHandle;
	float transform[3][4] = {}; // row-major 3x4
	uint32_t instanceID = 0;
	uint32_t instanceMask = 0xFF;
	uint32_t hitGroupIndex = 0;
	uint32_t flags = TLASInstanceFlagNone; // TLASInstanceFlags, which a partitioned TLAS's instances share
	uint32_t instanceIndex = 0; // its slot
	uint32_t partition = 0; // below PartitionedTLASDesc::partitionCount, or PartitionedTLASGlobalPartition
	// A BLAS by its GPU address instead of blas (a cluster BLAS, which has no handle), when not 0.
	uint64_t blasAddress = 0;
	// World bounds the build takes instead of the BLAS's own. An instance whose BLAS the GPU changes later (an
	// UPDATE_INSTANCE operation) needs them, covering every BLAS it will have.
	bool explicitBounds = false;
	float boundsMin[3] = {};
	float boundsMax[3] = {};
};

// One instance write as a partitioned TLAS build reads it (EncodePartitionedTLASWrites): this many bytes, with the
// row-major 3x4 transform as 12 floats at its start, so a shader can move instances by rewriting those.
static constexpr uint32_t PartitionedTLASWriteStride = 104;

// Cluster acceleration structures (the Raytracing2 preview: CLASes built from triangles, and cluster BLASes built from
// CLASes), on the device capability partitioned TLASes need. Their arguments are D3D12's own structures, which the
// GPU or the CPU writes into buffers: D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS (ClusterTrianglesArgsSize
// bytes) and D3D12_RTAS_OPERATION_BUILD_BLAS_FROM_CLAS_ARGS (ClusterBLASArgsSize bytes).
static constexpr uint32_t ClusterTrianglesArgsSize = 80;
static constexpr uint32_t ClusterBLASArgsSize = 16;
static constexpr uint32_t ClusterAccelerationStructureAlignment = 128; // a CLAS's address
static constexpr uint32_t ClusterBLASAlignment = 256; // a cluster BLAS's address

enum class ClusterOperationMode : uint8_t
{
	ImplicitDestinations, // the results go one after another into resultData; their addresses to resultAddresses
	ExplicitDestinations, // each result goes to the address resultAddresses gives it
};

// The largest batch an operation is sized for: the counts it is given must not exceed them.
struct ClusterTrianglesLimits
{
	uint32_t maxArgCount = 0;
	uint32_t maxGeometryIndex = 0; // the largest geometry index of any triangle
	uint32_t maxTrianglesPerCluster = 0; // at most 256
	uint32_t maxVerticesPerCluster = 0; // unique vertex indices, at most 256
	uint32_t maxTotalTriangles = 0;
	uint32_t maxTotalVertices = 0;
};

struct ClusterBLASLimits
{
	uint32_t maxArgCount = 0;
	uint32_t maxTotalClusters = 0;
	uint32_t maxClustersPerArg = 0;
};

// resultBytes is the size of the whole batch's results with implicit destinations, or of the largest one result with
// explicit destinations.
struct ClusterOperationSizes
{
	uint64_t resultBytes = 0;
	uint64_t scratchBytes = 0;
};

// A place in a buffer, and the stride of the array there where it is one.
struct BufferAddress
{
	ResourceHandle buffer = InvalidResourceHandle;
	uint64_t offset = 0;
	uint32_t stride = 0;
};

// Where a batch of cluster operations reads and writes. The arguments, and their count, need
// rg::Access::AccelerationStructureBuildInput; resultData and the results AccelerationStructureBuildWrite; the scratch
// AccelerationStructureScratch. resultAddresses is written with implicit destinations (AccelerationStructureScratch,
// a UAV outside any acceleration structure buffer) and read with explicit ones (AccelerationStructureBuildInput).
struct ClusterOperationBatch
{
	BufferAddress args;
	BufferAddress argCount; // a uint the GPU wrote, which the count is the lesser of it and maxArgCount; none = maxArgCount
	BufferAddress resultData; // implicit destinations only
	BufferAddress resultAddresses; // 8-byte addresses
	BufferAddress scratch; // ClusterOperationSizes::scratchBytes, 256-byte aligned
};

enum class IndirectCommandType
{
	Dispatch,
	Draw,
	DispatchMesh
};

class ITextureCompressor
{
public:
	virtual ~ITextureCompressor() = default;

	virtual bool Initialise() = 0;

	virtual bool IsReady() const = 0;

	virtual HRESULT Compress(const DirectX::ScratchImage &srcChain,
							 DXGI_FORMAT bcFormat,
							 DirectX::ScratchImage &result) = 0;
};

class RenderContext
{
public:
	RenderContext() = default;
	virtual ~RenderContext() = default;
	virtual void CreatePerFrameResources() = 0;
	virtual void BeginFrame() = 0;
	virtual void EndFrame() = 0;
	virtual void BeginGraphicsCommandList() = 0;
	virtual void EndGraphicsCommandList() = 0;
	virtual void WaitForGPUIdle() = 0;
	virtual void Present() = 0;

	// Sets up the ImGui backend for this API; call once after CreatePerFrameResources.
	virtual void InitialiseImgui(void *hwnd) = 0;
	virtual void ImguiNewFrame() = 0;
	// Records ImGui's draw data into the current graphics command list; call before ending it.
	virtual void ImguiRender() = 0;

	virtual void SetGraphicsPipeline(PipelineHandle pipelineHandle) = 0;
	virtual void SetDescriptorHeaps() = 0;

	// GPU debug annotation (shows up as nested events in RenderDoc/PIX). Always pair Begin with End.
	virtual void BeginEvent(const std::string &label) = 0;
	virtual void EndEvent() = 0;

	// GPU timestamp profiling on the recording queue's command list. Results arrive framesInFlight frames later,
	// without stalling, and each scope keeps a rolling window of samples. Scopes may nest within a queue; always pair
	// Begin with End on the same queue. Scope names are shared by both queues, so keep them distinct.
	virtual void BeginProfileScope(const std::string &name) = 0;
	virtual void EndProfileScope() = 0;
	// Empty until the scope has at least one sample.
	virtual std::optional<GPUProfileScopeStats> GetProfileScopeStats(const std::string &name) const = 0;
	virtual std::vector<GPUProfileScopeStats> GetAllProfileScopeStats() const = 0;
	virtual void ResetProfiler() = 0;
	virtual void SetSRV(uint32_t shaderRegister, ResourceHandle resource) = 0;
	virtual void SetUAV(uint32_t shaderRegister, ResourceHandle resource) = 0;
	virtual void SetConstantBuffer(uint32_t shaderRegister, ResourceHandle resource) = 0;
	virtual void SetSRVByName(const std::string &name, ResourceHandle resource) = 0;
	virtual void SetUAVByName(const std::string &name, ResourceHandle resource) = 0;
	virtual void SetConstantBufferByName(const std::string &name, ResourceHandle resource) = 0;

	virtual void Draw(uint vertexCount = 3) = 0;

	virtual void DispatchMesh(uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ) = 0;

	// defines are Slang preprocessor defines ("NAME" or "NAME=VALUE"); use them for shader permutations.
	// allowClusteredGeometry: the shader's ray queries may meet cluster BLASes (SupportsClusterAccelerationStructures).
	virtual PipelineHandle CreateComputePipeline(const std::string &shaderPath,
												 const std::string &entryPoint,
												 const std::vector<std::string> &defines = {},
												 bool allowClusteredGeometry = false) = 0;
	virtual void SetComputePipeline(PipelineHandle pipelineHandle) = 0;
	virtual void Dispatch(uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ) = 0;
	virtual void SetCompute32BitConstants(const void *data, uint32_t num32BitValues) = 0;
	virtual void SetComputeSRV(uint32_t shaderRegister, ResourceHandle resource) = 0;
	virtual void SetComputeUAV(uint32_t shaderRegister, ResourceHandle resource) = 0;
	virtual void SetComputeConstantBuffer(uint32_t shaderRegister, ResourceHandle resource) = 0;
	virtual void SetComputeSRVByName(const std::string &name, ResourceHandle resource) = 0;
	virtual void SetComputeUAVByName(const std::string &name, ResourceHandle resource) = 0;
	virtual void SetComputeConstantBufferByName(const std::string &name, ResourceHandle resource) = 0;
	virtual void SetComputeScalarByName(const std::string &name, const void *data, uint32_t sizeInBytes) = 0;

	virtual PipelineHandle CreateRaytracingPipeline(const std::string &shaderPath,
													const RaytracingPipelineDesc &pipelineDesc) = 0;
	virtual void SetRaytracingPipeline(PipelineHandle pipelineHandle) = 0;
	// Destroys a graphics, compute or raytracing pipeline now, with the constant buffers made for its scalars, and its
	// handle may be handed out again: no command list in flight may still use it. Unknown handles are ignored.
	virtual void DestroyPipeline(PipelineHandle pipelineHandle) = 0;
	// Root constants go wherever the raytracing shader's g_PushConstants/pushConstants CBV is declared.
	virtual void SetRaytracing32BitConstants(const void *data, uint32_t num32BitValues) = 0;
	virtual void SetRaytracingSRV(uint32_t shaderRegister, ResourceHandle resource) = 0;
	virtual void SetRaytracingUAV(uint32_t shaderRegister, ResourceHandle resource) = 0;
	virtual void SetRaytracingConstantBuffer(uint32_t shaderRegister, ResourceHandle resource) = 0;
	virtual void SetRaytracingSRVByName(const std::string &name, ResourceHandle resource) = 0;
	virtual void SetRaytracingUAVByName(const std::string &name, ResourceHandle resource) = 0;
	virtual void SetRaytracingConstantBufferByName(const std::string &name, ResourceHandle resource) = 0;
	virtual void SetRaytracingScalarByName(const std::string &name, const void *data, uint32_t sizeInBytes) = 0;

	virtual ShaderExecutionReorderingSupport GetShaderExecutionReorderingSupport() const = 0;
	// DXR 1.2 opacity micromaps, for TraceRay with RaytracingPipelineDesc::allowOpacityMicromaps and for lib_6_9
	// ray queries with RAYQUERY_FLAG_ALLOW_OPACITY_MICROMAPS.
	virtual bool SupportsOpacityMicromaps() const = 0;

	// Cheap: running totals and the OS budget, which refreshes once per frame.
	virtual GPUMemoryStats GetMemoryStats() const = 0;

	virtual ShaderTableHandle CreateShaderTable(PipelineHandle raytracingPipeline) = 0;
	virtual void AddRayGenShaderRecord(ShaderTableHandle table, const std::string &exportName) = 0;
	virtual void AddMissShaderRecord(ShaderTableHandle table, const std::string &exportName) = 0;
	virtual void AddHitGroupShaderRecord(ShaderTableHandle table, const std::string &exportName) = 0;
	// Destroys a shader table now, and its handle may be handed out again: no command list in flight may still use
	// it. Destroy a raytracing pipeline's tables before the pipeline. Unknown handles are ignored.
	virtual void DestroyShaderTable(ShaderTableHandle table) = 0;
	virtual void BuildShaderTable(ShaderTableHandle table) = 0;
	virtual void DispatchRays(ShaderTableHandle table, uint32_t width, uint32_t height, uint32_t depth) = 0;

	// Builds and compacts the array on the compute queue before it returns, so BLASes can link it.
	virtual AccelerationStructureHandle CreateOpacityMicromapArray(std::span<const uint8_t> data,
																   std::span<const OpacityMicromap> micromaps) = 0;
	// One BLAS over the geometries, which GeometryIndex() numbers in span order.
	virtual AccelerationStructureHandle CreateBLAS(std::span<const BLASGeometry> geometries) = 0;
	AccelerationStructureHandle CreateBLAS(const BLASGeometry &geometry)
	{
		return CreateBLAS(std::span<const BLASGeometry>(&geometry, 1));
	}
	virtual AccelerationStructureHandle CreateTLAS(std::span<const TLASInstance> instances) = 0;
	virtual void BuildAccelerationStructure(AccelerationStructureHandle handle) = 0;
	// Replaces a TLAS's instances, as many as it was created with, and rebuilds it on the current
	// frame's graphics command list. Follow with UAVBarrierForAccelerationStructures before tracing it.
	virtual void UpdateTLAS(AccelerationStructureHandle handle, std::span<const TLASInstance> instances) = 0;
	virtual void BuildCompactedBLASes(std::span<const AccelerationStructureHandle> handles) = 0;
	virtual ResourceHandle GetAccelerationStructureSRV(AccelerationStructureHandle handle) = 0;
	// The buffer sizes a build of this TLAS needs, for BuildTLASInto.
	virtual TLASBuildSizes GetTLASBuildSizes(AccelerationStructureHandle handle) const = 0;
	// Builds the TLAS into buffers made elsewhere, such as render graph transients, on the recording list, from
	// new instances (as many as at creation) or else the last ones. The destination needs
	// ResourceUsageFlags::AccelerationStructure, the scratch UnorderedAccess.
	virtual void BuildTLASInto(AccelerationStructureHandle handle,
							   ResourceHandle destination,
							   ResourceHandle scratch,
							   std::span<const TLASInstance> instances = {}) = 0;
	// A BLAS or TLAS buffer as a resource handle, for barriers such as a render graph import. A TLAS gives its SRV
	// handle; a BLAS's follows it to its compacted buffer, so ask again after BuildCompactedBLASes.
	virtual ResourceHandle GetAccelerationStructureResource(AccelerationStructureHandle handle) = 0;
	virtual void DestroyAccelerationStructure(AccelerationStructureHandle handle) = 0;

	// Partitioned TLASes (the Raytracing2 preview). Traced, viewed and destroyed like a TLAS: GetAccelerationStructureSRV,
	// GetAccelerationStructureResource and DestroyAccelerationStructure take their handles.
	virtual bool SupportsPartitionedTLAS() const = 0;
	// Makes count partitioned TLASes, each holding the instances (one per slot), and records their first builds on the
	// recording list. Follow with UAVBarrierForAccelerationStructures before tracing them. Throws before recording
	// anything if the device has none or the sizes are refused.
	virtual std::vector<AccelerationStructureHandle> CreatePartitionedTLASes(const PartitionedTLASDesc &desc,
																			 std::span<const PartitionedTLASInstance> instances,
																			 uint32_t count) = 0;
	// The instance writes a build reads, PartitionedTLASWriteStride bytes each, into out (that many bytes per instance),
	// for buffers that UpdatePartitionedTLAS reads.
	virtual void EncodePartitionedTLASWrites(std::span<const PartitionedTLASInstance> instances,
											 std::span<std::byte> out) const = 0;
	// Rewrites writeCount instances in place, from the writes at offset bytes (a multiple of 8) into buffer writes, on
	// the recording list; only the partitions those instances are in, or were in, are rebuilt. The writes need
	// rg::Access::AccelerationStructureBuildInput, the PTLAS AccelerationStructureBuildWrite. Builds share one scratch
	// buffer, so they are serialised. Follow with UAVBarrierForAccelerationStructures before tracing it.
	virtual void UpdatePartitionedTLAS(AccelerationStructureHandle handle,
									   ResourceHandle writes,
									   uint64_t offset,
									   uint32_t writeCount) = 0;
	virtual void UAVBarrierForAccelerationStructures() = 0;

	// Cluster acceleration structures (see ClusterOperationBatch): whether the device has them (and partitioned TLASes),
	// the sizes an operation needs, and the operations, on the recording list. Follow a build with
	// UAVBarrierForAccelerationStructures before another build reads its results.
	virtual bool SupportsClusterAccelerationStructures() const = 0;
	virtual ClusterOperationSizes GetClusterTrianglesSizes(const ClusterTrianglesLimits &limits,
															 ClusterOperationMode mode) = 0;
	virtual ClusterOperationSizes GetClusterBLASSizes(const ClusterBLASLimits &limits, ClusterOperationMode mode) = 0;
	virtual void BuildClustersFromTriangles(const ClusterTrianglesLimits &limits,
											ClusterOperationMode mode,
											const ClusterOperationBatch &batch) = 0;
	virtual void BuildClusterBLASes(const ClusterBLASLimits &limits,
									ClusterOperationMode mode,
									const ClusterOperationBatch &batch) = 0;
	// Applies operations a shader wrote to a partitioned TLAS as last built, in place:
	// D3D12_RTAS_PARTITIONED_TLAS_OPERATION structures (at most one of each type, 24 bytes each) at ops and their uint
	// count at opCount, both with rg::Access::AccelerationStructureBuildInput, as do the instance arguments they point at.
	virtual void UpdatePartitionedTLASFromGPU(AccelerationStructureHandle handle,
											  const BufferAddress &opCount,
											  const BufferAddress &ops) = 0;
	// A buffer's GPU address, for arguments that hold addresses (cluster operations, partitioned TLAS writes).
	virtual uint64_t GetBufferGPUAddress(ResourceHandle buffer) const = 0;

	// pipeline supplies the root signature for root-constants > 0; ignored otherwise (pass InvalidPipelineHandle).
	virtual CommandSignatureHandle CreateCommandSignature(IndirectCommandType type,
														  uint32_t rootConstantsSizeInBytes,
														  PipelineHandle pipeline) = 0;
	virtual void ExecuteIndirect(CommandSignatureHandle signature,
								 ResourceHandle argumentBuffer,
								 uint64_t argumentBufferOffset,
								 uint32_t maxCommandCount,
								 ResourceHandle countBuffer = InvalidResourceHandle,
								 uint64_t countBufferOffset = 0) = 0;

	virtual void SetPrimitiveTopology(PrimitiveTopology topology = PrimitiveTopology::TriangleList) = 0;
	virtual void ClearRenderTarget(Resource renderTarget, float clearColour[4]) = 0;
	virtual void ClearDepthStencil(Resource depthStencil, float depth = 1.0f, uint8_t stencil = 0) = 0;
	virtual void ClearUAVBufferUint(ResourceHandle handle, uint32_t clearValue = 0) = 0;
	virtual void SetRenderTargets(const Resource *renderTargets,
								  uint numRenderTargets,
								  Resource depthStencil = {},
								  bool readOnly = false) = 0;
	virtual void SetViewport(const Viewport &viewport) = 0;
	virtual void SetScissorRect(const ScissorRect &scissorRect) = 0;

	virtual Resource GetCurrentBackBuffer() = 0;
	virtual ResourceHandle GetCurrentBackBufferHandle() const = 0;
	virtual Format GetBackBufferFormat() const = 0;
	// Resizes the swapchain to the window's new size and switches it between SDR and HDR10, keeping everything else.
	// Call between frames: it waits for the GPU. The back buffer handles change, and GetUseHDR says whether HDR10 took
	// (it stays SDR when the output cannot present HDR10).
	virtual void ResizeSwapchain(uint width, uint height, bool useHDR) = 0;

	virtual PipelineHandle CreateGraphicsPipeline(const std::string &shaderPath,
												  std::span<PipelineEntryPoint> entryPoints,
												  const GraphicsPipelineCreateInfo &pipelineInfo) = 0;

	virtual ResourceHandle CreateTexture(const TextureDesc &desc, ResourceViewType viewType) = 0;
	virtual ResourceHandle CreateBuffer(const BufferDesc &desc, ResourceViewType viewType) = 0;

	// Additional bindless view (non-owning) over an existing texture, e.g. UAV bake -> SRV sample, or a
	// UAV over one mip of a cube map (dimension = TextureCube: all six faces as a 2D array).
	// CAUTION: the handles track resource-state independently; only transition the owning handle,
	// and destroy views before the owner.
	virtual ResourceHandle CreateTextureView(ResourceHandle existingTexture, const TextureViewDesc &desc) = 0;

	virtual std::vector<ResourceHandle> CreateBufferArray(std::span<const BufferDesc> descs,
														  ResourceViewType viewType) = 0;

	virtual void SetComputeUAVTableByName(const std::string &name, ResourceHandle firstInArray) = 0;
	virtual void SetComputeSRVTableByName(const std::string &name, ResourceHandle firstInArray) = 0;
	virtual void SetUAVTableByName(const std::string &name, ResourceHandle firstInArray) = 0;

	virtual UploadBatchHandle BeginUpload() = 0;
	virtual void EndUpload(UploadBatchHandle batch) = 0;

	virtual ResourceHandle CreateBuffer(const BufferDesc &desc,
										ResourceViewType viewType,
										const void *initialData,
										UploadBatchHandle batch) = 0;
	virtual ResourceHandle CreateTexture(const TextureDesc &desc,
										 ResourceViewType viewType,
										 std::span<const TextureMipData> mipData,
										 UploadBatchHandle batch) = 0;

	virtual ResourceHandle CreateConstantBuffer(uint64_t sizeInBytes, const std::string &debugName = {}) = 0;
	virtual void UpdateConstantBuffer(ResourceHandle handle, const void *data, uint64_t sizeInBytes) = 0;

	virtual ResourceHandle CreateUploadBuffer(const BufferDesc &desc,
											  ResourceViewType viewType,
											  const void *initialData = nullptr) = 0;

	virtual void UpdateUploadBuffer(ResourceHandle handle, const void *data, uint64_t offset, uint64_t sizeInBytes) = 0;

	virtual void CopyTexture(ResourceHandle dstHandle, ResourceHandle srcHandle) = 0;

	virtual void CopyBufferRegion(ResourceHandle dstHandle,
								  uint64_t dstOffset,
								  ResourceHandle srcHandle,
								  uint64_t srcOffset,
								  uint64_t sizeInBytes) = 0;

	virtual void SetGraphics32BitConstants(const void *data, uint32_t num32BitValues) = 0;
	virtual ResourceViewInfo GetResourceViewInfo(ResourceHandle handle) const = 0;
	virtual Resource GetResource(ResourceHandle handle) const = 0;
	// Size, mips and format of a texture (a cube reads back as a six slice 2D array).
	virtual TextureDesc GetTextureDesc(ResourceHandle handle) const = 0;
	virtual void TransitionResource(ResourceHandle handle,
									ResourceLayout newLayout,
									ResourceSync newSync,
									ResourceAccess newAccess) = 0;

	// Barrier covering every resource at once, for ordering back-to-back dispatches that share a
	// large set of UAVs. Cheaper than transitioning each buffer individually when a whole pass
	// group has to be ordered as a unit.
	virtual void GlobalBarrier(ResourceSync syncBefore,
							   ResourceAccess accessBefore,
							   ResourceSync syncAfter,
							   ResourceAccess accessAfter) = 0;

	virtual void DestroyResource(ResourceHandle handle) = 0;

	// Swaps the textures behind two handles, views included, so a's bindless index reads b's texture from the next
	// submit on. Work already submitted keeps the old views: destroy b only once it has finished.
	virtual void SwapTextures(ResourceHandle a, ResourceHandle b) = 0;

	// Thread-safe, for a loader thread: makes a texture and copies the mips in on the copy queue, returning once the
	// copy is done. It touches none of the context's handles; AttachTexture, on the context's thread, gives it one.
	virtual std::unique_ptr<DetachedTexture> CreateDetachedTexture(const TextureDesc &desc,
																   std::span<const TextureMipData> mipData) = 0;
	virtual ResourceHandle AttachTexture(std::unique_ptr<DetachedTexture> texture, ResourceViewType viewType) = 0;

	virtual std::unique_ptr<ITextureCompressor> CreateTextureCompressor() = 0;

	// Multi-queue recording
	// Every recording call goes to this frame's list for the recording queue (Graphics by default).
	virtual void SetRecordingQueue(QueueType queue) = 0;
	virtual QueueType GetRecordingQueue() const = 0;
	// Opens this frame's list for the queue and binds descriptor heaps.
	// It can be reopened after SubmitQueue any number of times per frame.
	virtual void BeginQueueCommandList(QueueType queue) = 0;
	virtual bool IsQueueCommandListOpen(QueueType queue) const = 0;
	// Closes and executes the queue's open command list, then signals the queue's fence.
	virtual QueueSyncPoint SubmitQueue(QueueType queue) = 0;
	// GPU-side wait: work submitted to queue after this call starts only once point is reached.
	virtual void QueueWait(QueueType queue, const QueueSyncPoint &point) = 0;
	// The sync point covering everything submitted to queue so far (EndFrame's submit included).
	virtual QueueSyncPoint GetLastSyncPoint(QueueType queue) const = 0;
	// CPU-side wait.
	virtual void WaitForSyncPoint(const QueueSyncPoint &point) = 0;
	// Non-blocking: whether the GPU has reached point.
	virtual bool IsSyncPointComplete(const QueueSyncPoint &point) const = 0;

	// Explicit barriers in one call from the given before-states; tracking takes the after-states.
	// InvalidResourceHandle makes a global barrier, and barriers cover whole resources.
	virtual void RecordBarriers(std::span<const ResourceTransitionDesc> barriers) = 0;
	virtual ResourceState GetResourceState(ResourceHandle handle) const = 0;

	// Placed resources (memory aliasing)
	virtual ResourceAllocationInfo GetTextureAllocationInfo(const TextureDesc &desc) const = 0;
	virtual ResourceAllocationInfo GetBufferAllocationInfo(const BufferDesc &desc) const = 0;
	// A default-heap block that buffers and textures can be placed in (needs resource heap tier 2).
	virtual MemoryHeapHandle CreateMemoryHeap(uint64_t sizeInBytes, const std::string &debugName = {}) = 0;
	// Destroy every resource placed in the heap first.
	virtual void DestroyMemoryHeap(MemoryHeapHandle heap) = 0;
	virtual ResourceHandle CreatePlacedTexture(MemoryHeapHandle heap,
												 uint64_t offset,
												 const TextureDesc &desc,
												 ResourceViewType viewType) = 0;
	virtual ResourceHandle CreatePlacedBuffer(MemoryHeapHandle heap,
												uint64_t offset,
												const BufferDesc &desc,
												ResourceViewType viewType) = 0;

	// Readback
	// Persistently mapped readback buffer for reading GPU results on the CPU.
	virtual ResourceHandle CreateReadbackBuffer(const BufferDesc &desc) = 0;
	// Copies bytes out of a readback buffer. Wait for the GPU work that wrote it first.
	virtual void ReadReadbackBuffer(ResourceHandle handle, void *dst, uint64_t offset, uint64_t sizeInBytes) const = 0;

	uint GetCurrentFrameIndex() const
	{
		return currentFrameIndex_;
	}

	uint GetFramesInFlight() const
	{
		return framesInFlight_;
	}

	uint GetSwapchainImageCount() const
	{
		return swapchainImageCount_;
	}

	uint GetCurrentFrame() const
	{
		return currentFrame_;
	}

	// Output/swapchain resolution: the window's, changed by ResizeSwapchain.
	uint GetWindowWidth() const
	{
		return windowWidth_;
	}

	uint GetWindowHeight() const
	{
		return windowHeight_;
	}

	uint GetRenderWidth() const
	{
		return renderWidth_ == 0 ? windowWidth_ : renderWidth_;
	}

	uint GetRenderHeight() const
	{
		return renderHeight_ == 0 ? windowHeight_ : renderHeight_;
	}

	void SetRenderResolution(uint width, uint height)
	{
		renderWidth_ = width;
		renderHeight_ = height;
	}

	bool GetUseHDR() const
	{
		return useHDR_;
	}

protected:
	uint currentFrame_ = 0;
	uint currentFrameIndex_ = 0;
	uint framesInFlight_ = 0;
	uint swapchainImageCount_ = 0;
	uint windowWidth_ = 0;
	uint windowHeight_ = 0;
	uint renderWidth_ = 0;
	uint renderHeight_ = 0;
	bool useHDR_ = false;
};

// Called with the API's native device (ID3D12Device * for D3D12) as soon as it is created, before any queue or swap
// chain: for middleware that must see the device first.
using DeviceCreatedCallback = std::function<void(void *nativeDevice)>;

RenderContext *CreateRenderContext(Window *window,
								   RenderAPI api,
								   uint framesInFlight,
								   uint swapchainImageCount,
								   bool useSoftwareAdapter = false,
								   bool useHDR = false,
								   const DeviceCreatedCallback &onDeviceCreated = {});
