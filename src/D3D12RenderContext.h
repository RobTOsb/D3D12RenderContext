#pragma once

#include "D3D12RHI.h"
#include "RenderContext.h"

#include <functional>
#include <set>
#include <utility>


class Window;
class D3D12ImguiRenderer;

class D3D12RenderContext final : public RenderContext
{
public:
	// onDeviceCreated, if set, is given the native ID3D12Device as soon as it exists, before the queues and the swap
	// chain are made: for middleware (NVIDIA Streamline) that must know the device before those are created.
	D3D12RenderContext(Window *window,
					   uint framesInFlight = 3,
					   uint swapchainImageCount = 3,
					   bool useSoftwareAdapter = false,
					   bool useHDR = false,
					   const DeviceCreatedCallback &onDeviceCreated = {});
	~D3D12RenderContext() override;

	D3D12Device *GetDevice() const
	{
		return device_.get();
	}

	D3D12CommandQueue *GetGraphicsQueue() const
	{
		return graphicsQueue_.get();
	}

	D3D12CommandQueue *GetComputeQueue() const
	{
		return computeQueue_.get();
	}

	D3D12DescriptorHeap *GetDescriptorHeap() const
	{
		return resourceDescriptorHeap_.get();
	}

	ID3D12GraphicsCommandList *GetNativeGraphicsCommandList() const
	{
		return perFrameResources_[currentFrameIndex_].graphicsCommandList->GetNativeCommandList().Get();
	}

	ID3D12Resource *GetNativeResource(ResourceHandle handle) const
	{
		return GetResource(handle).kind == ResourceKind::Unknown
					   ? nullptr
					   : static_cast<D3D12Resource *>(GetResource(handle).ptr)->GetResource();
	}

	Resource GetCurrentBackBuffer() override
	{
		return Resource{ swapchain_->GetCurrentBackBuffer(), ResourceKind::Texture };
	}

	ResourceHandle GetCurrentBackBufferHandle() const override
	{
		return backBufferHandles_[swapchain_->GetCurrentBackBufferIndex()];
	}

	Format GetBackBufferFormat() const override
	{
		return static_cast<Format>(swapchain_->GetBackBufferFormat());
	}

	void ResizeSwapchain(uint width, uint height, bool useHDR) override;

	void CreatePerFrameResources() override;
	void BeginFrame() override;
	void EndFrame() override;
	void BeginGraphicsCommandList() override;
	void EndGraphicsCommandList() override;
	void WaitForGPUIdle() override;
	void Present() override;

	void InitialiseImgui(void *hwnd) override;
	void ImguiNewFrame() override;
	void ImguiRender() override;

	void SetGraphicsPipeline(PipelineHandle pipelineHandle) override;
	void SetDescriptorHeaps() override;
	void BeginEvent(const std::string &label) override;
	void EndEvent() override;

	void BeginProfileScope(const std::string &name) override;
	void EndProfileScope() override;
	std::optional<GPUProfileScopeStats> GetProfileScopeStats(const std::string &name) const override;
	std::vector<GPUProfileScopeStats> GetAllProfileScopeStats() const override;
	void ResetProfiler() override;
	void SetSRV(uint32_t shaderRegister, ResourceHandle resource) override;
	void SetUAV(uint32_t shaderRegister, ResourceHandle resource) override;
	void SetConstantBuffer(uint32_t shaderRegister, ResourceHandle resource) override;
	void SetSRVByName(const std::string &name, ResourceHandle resource) override;
	void SetUAVByName(const std::string &name, ResourceHandle resource) override;
	void SetConstantBufferByName(const std::string &name, ResourceHandle resource) override;

	void Draw(uint vertexCount = 3) override;
	void DispatchMesh(uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ) override;

	PipelineHandle CreateComputePipeline(const std::string &shaderPath,
										 const std::string &entryPoint,
										 const std::vector<std::string> &defines = {},
										 bool allowClusteredGeometry = false) override;
	void SetComputePipeline(PipelineHandle pipelineHandle) override;
	void Dispatch(uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ) override;
	void SetCompute32BitConstants(const void *data, uint32_t num32BitValues) override;
	void SetComputeSRV(uint32_t shaderRegister, ResourceHandle resource) override;
	void SetComputeUAV(uint32_t shaderRegister, ResourceHandle resource) override;
	void SetComputeConstantBuffer(uint32_t shaderRegister, ResourceHandle resource) override;
	void SetComputeSRVByName(const std::string &name, ResourceHandle resource) override;
	void SetComputeUAVByName(const std::string &name, ResourceHandle resource) override;
	void SetComputeConstantBufferByName(const std::string &name, ResourceHandle resource) override;
	void SetComputeScalarByName(const std::string &name, const void *data, uint32_t sizeInBytes) override;

	PipelineHandle CreateRaytracingPipeline(const std::string &shaderPath,
											const RaytracingPipelineDesc &pipelineDesc) override;
	void SetRaytracingPipeline(PipelineHandle pipelineHandle) override;
	void DestroyPipeline(PipelineHandle pipelineHandle) override;
	void SetRaytracing32BitConstants(const void *data, uint32_t num32BitValues) override;
	void SetRaytracingSRV(uint32_t shaderRegister, ResourceHandle resource) override;
	void SetRaytracingUAV(uint32_t shaderRegister, ResourceHandle resource) override;
	void SetRaytracingConstantBuffer(uint32_t shaderRegister, ResourceHandle resource) override;
	void SetRaytracingSRVByName(const std::string &name, ResourceHandle resource) override;
	void SetRaytracingUAVByName(const std::string &name, ResourceHandle resource) override;
	void SetRaytracingConstantBufferByName(const std::string &name, ResourceHandle resource) override;
	void SetRaytracingScalarByName(const std::string &name, const void *data, uint32_t sizeInBytes) override;

	ShaderExecutionReorderingSupport GetShaderExecutionReorderingSupport() const override;
	bool SupportsOpacityMicromaps() const override;

	GPUMemoryStats GetMemoryStats() const override;

	ShaderTableHandle CreateShaderTable(PipelineHandle raytracingPipeline) override;
	void AddRayGenShaderRecord(ShaderTableHandle table, const std::string &exportName) override;
	void AddMissShaderRecord(ShaderTableHandle table, const std::string &exportName) override;
	void AddHitGroupShaderRecord(ShaderTableHandle table, const std::string &exportName) override;
	void BuildShaderTable(ShaderTableHandle table) override;
	void DestroyShaderTable(ShaderTableHandle table) override;
	void DispatchRays(ShaderTableHandle table, uint32_t width, uint32_t height, uint32_t depth) override;

	AccelerationStructureHandle CreateOpacityMicromapArray(std::span<const uint8_t> data,
														   std::span<const OpacityMicromap> micromaps) override;
	AccelerationStructureHandle CreateBLAS(std::span<const BLASGeometry> geometries) override;
	AccelerationStructureHandle CreateTLAS(std::span<const TLASInstance> instances) override;
	void BuildAccelerationStructure(AccelerationStructureHandle handle) override;
	void UpdateTLAS(AccelerationStructureHandle handle, std::span<const TLASInstance> instances) override;
	void BuildCompactedBLASes(std::span<const AccelerationStructureHandle> handles) override;
	ResourceHandle GetAccelerationStructureSRV(AccelerationStructureHandle handle) override;
	TLASBuildSizes GetTLASBuildSizes(AccelerationStructureHandle handle) const override;
	void BuildTLASInto(AccelerationStructureHandle handle,
					   ResourceHandle destination,
					   ResourceHandle scratch,
					   std::span<const TLASInstance> instances) override;
	ResourceHandle GetAccelerationStructureResource(AccelerationStructureHandle handle) override;
	void DestroyAccelerationStructure(AccelerationStructureHandle handle) override;
	void UAVBarrierForAccelerationStructures() override;
	bool SupportsPartitionedTLAS() const override;
	std::vector<AccelerationStructureHandle> CreatePartitionedTLASes(const PartitionedTLASDesc &desc,
																	 std::span<const PartitionedTLASInstance> instances,
																	 uint32_t count) override;
	void EncodePartitionedTLASWrites(std::span<const PartitionedTLASInstance> instances,
									 std::span<std::byte> out) const override;
	void UpdatePartitionedTLAS(AccelerationStructureHandle handle,
							   ResourceHandle writes,
							   uint64_t offset,
							   uint32_t writeCount) override;
	bool SupportsClusterAccelerationStructures() const override;
	ClusterOperationSizes GetClusterTrianglesSizes(const ClusterTrianglesLimits &limits,
													 ClusterOperationMode mode) override;
	ClusterOperationSizes GetClusterBLASSizes(const ClusterBLASLimits &limits, ClusterOperationMode mode) override;
	void BuildClustersFromTriangles(const ClusterTrianglesLimits &limits,
									ClusterOperationMode mode,
									const ClusterOperationBatch &batch) override;
	void BuildClusterBLASes(const ClusterBLASLimits &limits,
							ClusterOperationMode mode,
							const ClusterOperationBatch &batch) override;
	void UpdatePartitionedTLASFromGPU(AccelerationStructureHandle handle,
									  const BufferAddress &opCount,
									  const BufferAddress &ops) override;
	uint64_t GetBufferGPUAddress(ResourceHandle buffer) const override;

	CommandSignatureHandle CreateCommandSignature(IndirectCommandType type,
												  uint32_t rootConstantsSizeInBytes,
												  PipelineHandle pipeline) override;
	void ExecuteIndirect(CommandSignatureHandle signature,
						 ResourceHandle argumentBuffer,
						 uint64_t argumentBufferOffset,
						 uint32_t maxCommandCount,
						 ResourceHandle countBuffer = InvalidResourceHandle,
						 uint64_t countBufferOffset = 0) override;

	void SetPrimitiveTopology(PrimitiveTopology topology = PrimitiveTopology::TriangleList) override;
	void ClearRenderTarget(Resource renderTarget, float clearColour[4]) override;
	void ClearDepthStencil(Resource depthStencil, float depth = 1.0f, uint8_t stencil = 0) override;
	void ClearUAVBufferUint(ResourceHandle handle, uint32_t clearValue = 0) override;
	void SetRenderTargets(const Resource *renderTargets,
						  uint numRenderTargets,
						  Resource depthStencil = {},
						  bool readOnly = false) override;
	void SetViewport(const Viewport &viewport) override;
	void SetScissorRect(const ScissorRect &scissorRect) override;
	void SetGraphics32BitConstants(const void *data, uint32_t num32BitValues) override;

	PipelineHandle CreateGraphicsPipeline(const std::string &shaderPath,
										  std::span<PipelineEntryPoint> entryPoints,
										  const GraphicsPipelineCreateInfo &pipelineInfo) override;

	ResourceHandle CreateTexture(const TextureDesc &desc, ResourceViewType viewType) override;
	ResourceHandle CreateBuffer(const BufferDesc &desc, ResourceViewType viewType) override;
	ResourceHandle CreateTextureView(ResourceHandle existingTexture, const TextureViewDesc &desc) override;

	std::vector<ResourceHandle> CreateBufferArray(std::span<const BufferDesc> descs,
													ResourceViewType viewType) override;
	void SetComputeUAVTableByName(const std::string &name, ResourceHandle firstInArray) override;
	void SetComputeSRVTableByName(const std::string &name, ResourceHandle firstInArray) override;
	void SetUAVTableByName(const std::string &name, ResourceHandle firstInArray) override;

	UploadBatchHandle BeginUpload() override;
	void EndUpload(UploadBatchHandle batch) override;
	ResourceHandle CreateBuffer(const BufferDesc &desc,
								  ResourceViewType viewType,
								  const void *initialData,
								  UploadBatchHandle batch) override;
	ResourceHandle CreateTexture(const TextureDesc &desc,
								   ResourceViewType viewType,
								   std::span<const TextureMipData> mipData,
								   UploadBatchHandle batch) override;

	ResourceHandle CreateConstantBuffer(uint64_t sizeInBytes, const std::string &debugName = {}) override;
	void UpdateConstantBuffer(ResourceHandle handle, const void *data, uint64_t sizeInBytes) override;

	ResourceHandle CreateUploadBuffer(const BufferDesc &desc,
										ResourceViewType viewType,
										const void *initialData = nullptr) override;
	void UpdateUploadBuffer(ResourceHandle handle, const void *data, uint64_t offset, uint64_t sizeInBytes) override;
	void CopyTexture(ResourceHandle dstHandle, ResourceHandle srcHandle) override;
	void CopyBufferRegion(ResourceHandle dstHandle,
						  uint64_t dstOffset,
						  ResourceHandle srcHandle,
						  uint64_t srcOffset,
						  uint64_t sizeInBytes) override;
	std::unique_ptr<ITextureCompressor> CreateTextureCompressor() override;
	ResourceViewInfo GetResourceViewInfo(ResourceHandle handle) const override;
	Resource GetResource(ResourceHandle handle) const override;
	TextureDesc GetTextureDesc(ResourceHandle handle) const override;
	void TransitionResource(ResourceHandle handle,
							ResourceLayout newLayout,
							ResourceSync newSync,
							ResourceAccess newAccess) override;
	void GlobalBarrier(ResourceSync syncBefore,
					   ResourceAccess accessBefore,
					   ResourceSync syncAfter,
					   ResourceAccess accessAfter) override;
	void DestroyResource(ResourceHandle handle) override;
	void SwapTextures(ResourceHandle a, ResourceHandle b) override;
	std::unique_ptr<DetachedTexture> CreateDetachedTexture(const TextureDesc &desc,
														   std::span<const TextureMipData> mipData) override;
	ResourceHandle AttachTexture(std::unique_ptr<DetachedTexture> texture, ResourceViewType viewType) override;

	void SetRecordingQueue(QueueType queue) override;
	QueueType GetRecordingQueue() const override
	{
		return recordingQueue_;
	}
	void BeginQueueCommandList(QueueType queue) override;
	bool IsQueueCommandListOpen(QueueType queue) const override;
	QueueSyncPoint SubmitQueue(QueueType queue) override;
	void QueueWait(QueueType queue, const QueueSyncPoint &point) override;
	QueueSyncPoint GetLastSyncPoint(QueueType queue) const override;
	void WaitForSyncPoint(const QueueSyncPoint &point) override;
	bool IsSyncPointComplete(const QueueSyncPoint &point) const override;

	void RecordBarriers(std::span<const ResourceTransitionDesc> barriers) override;
	ResourceState GetResourceState(ResourceHandle handle) const override;

	ResourceAllocationInfo GetTextureAllocationInfo(const TextureDesc &desc) const override;
	ResourceAllocationInfo GetBufferAllocationInfo(const BufferDesc &desc) const override;
	MemoryHeapHandle CreateMemoryHeap(uint64_t sizeInBytes, const std::string &debugName = {}) override;
	void DestroyMemoryHeap(MemoryHeapHandle heap) override;
	ResourceHandle CreatePlacedTexture(MemoryHeapHandle heap,
										 uint64_t offset,
										 const TextureDesc &desc,
										 ResourceViewType viewType) override;
	ResourceHandle CreatePlacedBuffer(MemoryHeapHandle heap,
										uint64_t offset,
										const BufferDesc &desc,
										ResourceViewType viewType) override;

	ResourceHandle CreateReadbackBuffer(const BufferDesc &desc) override;
	void ReadReadbackBuffer(ResourceHandle handle, void *dst, uint64_t offset, uint64_t sizeInBytes) const override;

	void MarkRootParameterSet(const D3D12ReflectedRootSignature &rootSignature, uint32_t rootParameterIndex);

private:
	DescriptorHandle CreateTextureViewDescriptor(D3D12Resource *resource, const TextureViewDesc &desc);
	DescriptorHandle CreateBufferViewDescriptor(D3D12Resource *resource,
											ResourceViewType viewType,
											uint64_t sizeInBytes,
											uint32_t structureByteStride,
											bool accelerationStructure = false);

	// Registers non-owning ResourceEntry per swapchain back buffer.
	void RegisterSwapchainBackBuffers();

	ResourceHandle CreateTextureResourceAndView(const TextureDesc &desc,
												ResourceViewType viewType,
												D3D12Texture **outTexture);
	std::unique_ptr<D3D12Texture> MakeTexture(const TextureDesc &desc);
	ResourceHandle RegisterTexture(std::unique_ptr<D3D12Texture> texture,
								   const TextureDesc &desc,
								   ResourceViewType viewType);
	std::unique_ptr<D3D12Buffer> RecordTextureUpload(D3D12CommandList &cmdList,
													 D3D12Texture *texture,
													 const TextureDesc &desc,
													 std::span<const TextureMipData> mipData);
	ResourceHandle CreateBufferResourceAndView(const BufferDesc &desc,
											   ResourceViewType viewType,
											   D3D12Buffer **outBuffer);

	std::unique_ptr<D3D12Device> device_;
	std::unique_ptr<D3D12CommandQueue> graphicsQueue_;
	std::unique_ptr<D3D12CommandQueue> copyQueue_;
	std::unique_ptr<D3D12CommandQueue> computeQueue_;
	std::unique_ptr<D3D12Swapchain> swapchain_;
	std::unique_ptr<D3D12DescriptorHeap> resourceDescriptorHeap_;
	std::unique_ptr<D3D12ImguiRenderer> imguiRenderer_;
	std::unique_ptr<D3D12GPUProfiler> gpuProfiler_; // created with the per-frame resources
	std::unique_ptr<D3D12GPUProfiler> computeProfiler_; // the compute queue's timestamps, resolved at each submit
	D3D12GPUProfiler *GetProfiler(QueueType queue) const;
	std::unique_ptr<D3D12DescriptorHeap> cpuOnlyDescriptorHeap_;
	std::unique_ptr<SlangShaderCompiler> shaderCompiler_;

	struct UploadBatchEntry
	{
		std::unique_ptr<D3D12CommandList> cmdList; // Copy-type command list, one per batch
		std::unique_ptr<D3D12Fence> fence;
		std::vector<std::unique_ptr<D3D12Resource>> stagingBuffers; // kept alive until the wait in EndUpload completes
		bool hasCopyWork = false;
	};

	std::unordered_map<UploadBatchHandle, UploadBatchEntry> uploadBatches_;
	UploadBatchHandle nextUploadBatchHandle_ = 0;

	std::unordered_map<PipelineHandle, std::unique_ptr<D3D12GraphicsPipeline>> graphicsPipelines_;
	std::unordered_map<PipelineHandle, std::unique_ptr<D3D12ComputePipeline>> computePipelines_;
	std::unordered_map<PipelineHandle, std::unique_ptr<D3D12RaytracingPipeline>> raytracingPipelines_;
	PipelineHandle nextPipelineHandle_ = 0;
	std::vector<PipelineHandle> freePipelineHandles_; // destroyed, to hand out again before nextPipelineHandle_
	PipelineHandle AllocatePipelineHandle();
	D3D12GraphicsPipeline *currentGraphicsPipeline_ = nullptr;
	D3D12ComputePipeline *currentComputePipeline_ = nullptr;
	D3D12RaytracingPipeline *currentRaytracingPipeline_ = nullptr;

	enum class PipelineKind
	{
		None,
		Graphics,
		Compute,
		Raytracing
	};
	struct RootParameterTracker
	{
		const D3D12ReflectedRootSignature *rootSignature = nullptr;
		// A root signature costs at most 64 DWORDs and every parameter costs at least one, so a
		// parameter index never reaches 64 and a 64-bit mask always suffices.
		uint64_t requiredMask = 0;
		uint64_t setMask = 0;
	};

	// Records which parameters of rootSignature must be set by hand, and clears the "set" state.
	void BeginRootParameterTracking(RootParameterTracker &tracker, const D3D12ReflectedRootSignature &rootSignature);
	// Reports any parameter of the most recently bound pipeline that was never set.
	void ValidateRootParameters(const char *callSite);

	RootParameterTracker graphicsRootParameters_;
	RootParameterTracker computeRootParameters_;
	RootParameterTracker raytracingRootParameters_;
	PipelineKind lastBoundPipelineKind_ = PipelineKind::None;
	std::set<std::pair<const D3D12ReflectedRootSignature *, uint32_t>> reportedRootParameters_;

	struct ScalarCBKey
	{
		const void *pipeline;
		std::string cbufferName;
		bool operator==(const ScalarCBKey &other) const
		{
			return pipeline == other.pipeline && cbufferName == other.cbufferName;
		}
	};
	struct ScalarCBKeyHash
	{
		size_t operator()(const ScalarCBKey &key) const
		{
			return std::hash<const void *>()(key.pipeline) ^ (std::hash<std::string>()(key.cbufferName) << 1);
		}
	};
	std::unordered_map<ScalarCBKey, ResourceHandle, ScalarCBKeyHash> scalarConstantBuffers_;
	ResourceHandle GetOrCreateScalarConstantBuffer(const void *pipeline,
												   const std::string &cbufferName,
												   uint32_t sizeInBytes);

	std::unordered_map<ShaderTableHandle, std::unique_ptr<D3D12ShaderTable>> shaderTables_;
	ShaderTableHandle nextShaderTableHandle_ = 0;
	std::vector<ShaderTableHandle> freeShaderTableHandles_;

	enum class AccelerationStructureKind
	{
		BLAS,
		TLAS,
		OpacityMicromapArray,
		PartitionedTLAS
	};

	struct AccelerationStructureEntry
	{
		AccelerationStructureKind kind = AccelerationStructureKind::BLAS;
		std::unique_ptr<D3D12BottomLevelAS> blas;
		std::unique_ptr<D3D12TopLevelAS> tlas;
		std::unique_ptr<D3D12OpacityMicromapArray> opacityMicromaps;
		std::unique_ptr<D3D12PartitionedTLAS> partitionedTlas;
		ResourceHandle srvResourceHandle = InvalidResourceHandle; // lazily registered in resources_
	};

	// The buffer and address a TLAS or partitioned TLAS is traced from, or null for other kinds.
	static D3D12Resource *TopLevelResource(const AccelerationStructureEntry &entry);
	static D3D12_GPU_VIRTUAL_ADDRESS TopLevelAddress(const AccelerationStructureEntry &entry);
	// The one scratch buffer every partitioned TLAS build uses in turn, grown to at least bytes.
	D3D12_GPU_VIRTUAL_ADDRESS PartitionedTLASScratch(uint64_t bytes);
	// Orders a partitioned TLAS build after the last one, whose scratch it reuses.
	static void PartitionedTLASScratchBarrier(D3D12CommandList *cmdList);
	std::unique_ptr<D3D12Resource> partitionedTlasScratch_;
	uint64_t partitionedTlasScratchBytes_ = 0;
	mutable int partitionedTlasSupport_ = -1; // -1 until SupportsPartitionedTLAS has looked
	// An address in a buffer, or 0 for none; throws for a handle that is not a buffer.
	D3D12_GPU_VIRTUAL_ADDRESS ResolveBufferAddress(const BufferAddress &address, const char *what) const;
	void ExecuteClusterOperation(const D3D12_RTAS_OPERATION_INPUTS &inputs, const ClusterOperationBatch &batch);
	
	std::unordered_map<AccelerationStructureHandle, AccelerationStructureEntry> accelerationStructures_;
	std::vector<D3D12TLASInstanceDesc> ToNativeTLASInstances(std::span<const TLASInstance> instances) const;
	// Records commands on a compute queue command list, submits them and waits for them to finish.
	void SubmitComputeAndWait(const std::function<void(D3D12CommandList &)> &record);
	AccelerationStructureHandle nextAccelerationStructureHandle_ = 0;

	std::unordered_map<CommandSignatureHandle, Microsoft::WRL::ComPtr<ID3D12CommandSignature>> commandSignatures_;
	CommandSignatureHandle nextCommandSignatureHandle_ = 0;

	struct ResourceEntry
	{
		// Null for non-owned entries (e.g. swapchain back buffers).
		std::unique_ptr<D3D12Resource> ownedResource;
		D3D12Resource *resourcePtr = nullptr;
		bool isBuffer = false;
		void *mappedData = nullptr; // non-null for persistently-mapped constant buffers
		DescriptorHandle descriptorIndex = InvalidDescriptorHandle;
		ResourceLayout currentLayout = ResourceLayout::Undefined;
		ResourceSync currentSync = ResourceSync::None;
		ResourceAccess currentAccess = ResourceAccess::Common;
	};

	std::unordered_map<ResourceHandle, ResourceEntry> resources_;
	ResourceHandle nextResourceHandle_ = 0;

	std::vector<ResourceHandle> backBufferHandles_;

	struct PerFrameResources
	{
		std::unique_ptr<D3D12CommandAllocator> graphicsCommandAllocator;
		std::unique_ptr<D3D12CommandList> graphicsCommandList;
		std::unique_ptr<D3D12Fence> fence;
		uint64_t fenceValue = 0;

		std::unique_ptr<D3D12CommandAllocator> computeCommandAllocator;
		std::unique_ptr<D3D12CommandList> computeCommandList;
		// Compute-queue fence value of this frame's last compute submit: the compute allocator may only
		// be reset once it is reached.
		uint64_t computeFenceValue = 0;

		bool listOpen[kQueueTypeCount] = {};
		// Buffers this frame's commands read that nothing else keeps, released when the frame's slot comes round
		// again (BeginFrame), after its fence.
		std::vector<std::unique_ptr<D3D12Resource>> retired;
	};

	std::vector<PerFrameResources> perFrameResources_;

	D3D12CommandList *GetQueueCommandList(PerFrameResources &frameResources, QueueType queue) const
	{
		return queue == QueueType::Compute ? frameResources.computeCommandList.get()
										   : frameResources.graphicsCommandList.get();
	}

	// The list every recording call writes to: this frame's list for recordingQueue_.
	D3D12CommandList *RecordingList(PerFrameResources &frameResources) const
	{
		return GetQueueCommandList(frameResources, recordingQueue_);
	}

	D3D12CommandQueue *GetQueue(QueueType queue) const
	{
		return queue == QueueType::Compute ? computeQueue_.get() : graphicsQueue_.get();
	}

	ResourceHandle RegisterResource(std::unique_ptr<D3D12Resource> resource,
									bool isBuffer,
									DescriptorHandle descriptorIndex,
									void *mappedData = nullptr);

	QueueType recordingQueue_ = QueueType::Graphics;
	// One monotonically increasing fence per queue, signalled by SubmitQueue (and by EndFrame for Graphics).
	std::unique_ptr<D3D12Fence> queueFences_[kQueueTypeCount];
	uint64_t queueFenceValues_[kQueueTypeCount] = {};

	std::unordered_map<MemoryHeapHandle, Microsoft::WRL::ComPtr<D3D12MA::Allocation>> memoryHeaps_;
	MemoryHeapHandle nextMemoryHeapHandle_ = 0;
};
