#include "D3D12RenderContext.h"


#include "D3D12ImguiRenderer.h"
#include "GPUEncoder.h"
#include "Window.h"

#include "fmtlog.h"

#include <format>
#include <execution>
#include <numeric>
#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <limits>

static uint64_t AlignUp(uint64_t size, uint64_t alignment)
{
	return (size + alignment - 1) & ~(alignment - 1);
}

namespace
{
	class D3D12TextureCompressor final : public ITextureCompressor
	{
	public:
		D3D12TextureCompressor(D3D12Device *device, D3D12CommandQueue *computeQueue) :
			encoder_(device, computeQueue)
		{
		}

		bool Initialise() override
		{
			return encoder_.Initialise();
		}

		bool IsReady() const override
		{
			return encoder_.IsReady();
		}

		HRESULT Compress(const DirectX::ScratchImage &srcChain,
						 DXGI_FORMAT bcFormat,
						 DirectX::ScratchImage &result) override
		{
			return encoder_.Compress(srcChain, bcFormat, result);
		}

	private:
		GPUEncoder encoder_;
	};
} // namespace

D3D12RenderContext::D3D12RenderContext(Window *window,
									   uint framesInFlight,
									   uint swapchainImageCount,
									   bool useSoftwareAdapter,
									   bool useHDR,
									   const DeviceCreatedCallback &onDeviceCreated)
{
	device_ = std::make_unique<D3D12Device>(useSoftwareAdapter);
	if (onDeviceCreated)
	{
		onDeviceCreated(device_->GetNativeDevice().Get());
	}
	graphicsQueue_ = std::make_unique<D3D12CommandQueue>(device_->GetNativeDevice(), D3D12QueueType::Graphics);
	copyQueue_ = std::make_unique<D3D12CommandQueue>(device_->GetNativeDevice(), D3D12QueueType::Copy);
	computeQueue_ = std::make_unique<D3D12CommandQueue>(device_->GetNativeDevice(), D3D12QueueType::Compute);

	swapchain_ = device_->CreateSwapchain(graphicsQueue_.get(),
										  window->GetNativeWindow(),
										  window->GetWidth(),
										  window->GetHeight(),
										  swapchainImageCount,
										  useHDR);

	resourceDescriptorHeap_ =
			std::make_unique<D3D12DescriptorHeap>(device_->GetNativeDevice(),
												  1'000'000, // max size of the resource descriptor heap
												  D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
												  framesInFlight);

	// Same size/index space as resourceDescriptorHeap_, just non-shader-visible: lets
	// ClearUAVBufferUint create a CPU-only view at the same index as an existing resource's
	// shader-visible one, which ClearUnorderedAccessViewUint requires.
	cpuOnlyDescriptorHeap_ = std::make_unique<D3D12DescriptorHeap>(device_->GetNativeDevice(),
																   1'000'000,
																   D3D12_DESCRIPTOR_HEAP_FLAG_NONE);

	shaderCompiler_ = std::make_unique<SlangShaderCompiler>();

	framesInFlight_ = framesInFlight;
	swapchainImageCount_ = swapchain_->GetImageCount();

	windowWidth_ = window->GetWidth();
	windowHeight_ = window->GetHeight();
	useHDR_ = useHDR;

	RegisterSwapchainBackBuffers();
}

D3D12RenderContext::~D3D12RenderContext()
{
	if (!perFrameResources_.empty())
	{
		WaitForGPUIdle();

		D3D12Fence shutdownFence(device_->GetNativeDevice(), 0);
		shutdownFence.Signal(graphicsQueue_.get(), 1);
		shutdownFence.Wait(1);
	}
}

void D3D12RenderContext::CreatePerFrameResources()
{
	perFrameResources_.resize(framesInFlight_);

	for (uint i = 0; i < framesInFlight_; ++i)
	{
		perFrameResources_[i].graphicsCommandAllocator =
				device_->CreateCommandAllocator(D3D12CommandListType::Graphics);
		perFrameResources_[i].graphicsCommandList = perFrameResources_[i].graphicsCommandAllocator->CreateCommandList();
		perFrameResources_[i].fence = device_->CreateFence(0);
		perFrameResources_[i].fenceValue = 0;

		perFrameResources_[i].computeCommandAllocator = device_->CreateCommandAllocator(D3D12CommandListType::Compute);
		// Created closed (D3D12CommandList closes new lists); BeginQueueCommandList opens it.
		perFrameResources_[i].computeCommandList = perFrameResources_[i].computeCommandAllocator->CreateCommandList();
		perFrameResources_[i].computeFenceValue = 0;
	}

	for (uint32_t q = 0; q < kQueueTypeCount; ++q)
	{
		queueFences_[q] = device_->CreateFence(0);
		queueFenceValues_[q] = 0;
	}

	gpuProfiler_ = std::make_unique<D3D12GPUProfiler>(device_.get(), graphicsQueue_.get(), framesInFlight_);
	computeProfiler_ = std::make_unique<D3D12GPUProfiler>(device_.get(), GetQueue(QueueType::Compute), framesInFlight_);
}

void D3D12RenderContext::BeginFrame()
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];

	if (frameResources.fence->GetCompletedValue() < frameResources.fenceValue)
	{
		frameResources.fence->Wait(frameResources.fenceValue);
	}
	queueFences_[static_cast<uint32_t>(QueueType::Compute)]->Wait(frameResources.computeFenceValue);

	frameResources.retired.clear();
	frameResources.graphicsCommandAllocator->Reset();
	frameResources.computeCommandAllocator->Reset();
	recordingQueue_ = QueueType::Graphics;

	// The fence wait above means this slot's shader visible heaps are no longer in use by the GPU.
	resourceDescriptorHeap_->BeginFrame(currentFrameIndex_);

	// This slot's fences have passed, so the timestamps it resolved last time round are readable.
	gpuProfiler_->BeginFrame(currentFrameIndex_);
	computeProfiler_->BeginFrame(currentFrameIndex_);
}

void D3D12RenderContext::EndFrame()
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	frameResources.fenceValue++;

	const D3D12SubmitSyncInfo syncInfo = { .fence = frameResources.fence.get(),
									  .signalValue = frameResources.fenceValue,
									  .waitValues = nullptr };

	// Descriptors are read when the command list executes, so anything written while recording
	// this frame still makes it in.
	resourceDescriptorHeap_->Flush();

	D3D12CommandList *commandLists[] = { frameResources.graphicsCommandList.get() };
	graphicsQueue_->ExecuteCommandLists(commandLists, 1, syncInfo);
	computeProfiler_->EndFrame(nullptr); // each compute submit resolved its own timestamps

	// Also advance the graphics queue's own timeline so GetLastSyncPoint(Graphics) covers this submit.
	const uint32_t graphics = static_cast<uint32_t>(QueueType::Graphics);
	graphicsQueue_->Signal(queueFences_[graphics].get(), ++queueFenceValues_[graphics]);

	currentFrame_++;
	currentFrameIndex_ = currentFrame_ % framesInFlight_;
}

void D3D12RenderContext::BeginGraphicsCommandList()
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	frameResources.graphicsCommandList->BeginCommandList();
	frameResources.listOpen[static_cast<uint32_t>(QueueType::Graphics)] = true;
}

void D3D12RenderContext::EndGraphicsCommandList()
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	gpuProfiler_->EndFrame(frameResources.graphicsCommandList.get());
	frameResources.graphicsCommandList->EndCommandList();
	frameResources.listOpen[static_cast<uint32_t>(QueueType::Graphics)] = false;
}

void D3D12RenderContext::WaitForGPUIdle()
{
	for (uint i = 0; i < framesInFlight_; ++i)
	{
		auto &frameResources = perFrameResources_[i];
		if (frameResources.fence->GetCompletedValue() < frameResources.fenceValue)
		{
			frameResources.fence->Wait(frameResources.fenceValue);
		}
	}
	// Present queues work on the back buffer after the frame's own signals, so the graphics queue needs one past it.
	const uint32_t graphics = static_cast<uint32_t>(QueueType::Graphics);
	if (queueFences_[graphics])
	{
		graphicsQueue_->Signal(queueFences_[graphics].get(), ++queueFenceValues_[graphics]);
	}
	for (uint32_t q = 0; q < kQueueTypeCount; ++q)
	{
		if (queueFences_[q])
		{
			queueFences_[q]->Wait(queueFenceValues_[q]);
		}
	}
}

void D3D12RenderContext::SetRecordingQueue(QueueType queue)
{
	recordingQueue_ = queue;
}

void D3D12RenderContext::BeginQueueCommandList(QueueType queue)
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	const uint32_t q = static_cast<uint32_t>(queue);
	if (frameResources.listOpen[q])
	{
		throw std::runtime_error("BeginQueueCommandList: the queue's command list is already open.");
	}
	D3D12CommandList *list = GetQueueCommandList(frameResources, queue);
	list->BeginCommandList();
	list->SetDescriptorHeaps(resourceDescriptorHeap_.get());
	frameResources.listOpen[q] = true;
}

bool D3D12RenderContext::IsQueueCommandListOpen(QueueType queue) const
{
	return perFrameResources_[currentFrameIndex_].listOpen[static_cast<uint32_t>(queue)];
}

QueueSyncPoint D3D12RenderContext::SubmitQueue(QueueType queue)
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	const uint32_t q = static_cast<uint32_t>(queue);
	if (!frameResources.listOpen[q])
	{
		throw std::runtime_error("SubmitQueue: the queue's command list is not open.");
	}

	D3D12CommandList *list = GetQueueCommandList(frameResources, queue);
	GetProfiler(queue)->Resolve(list);
	list->EndCommandList();
	frameResources.listOpen[q] = false;

	// Copy this frame's new descriptors to the shader visible heap before the GPU reads them.
	// Slots in use by work in flight get identical bytes, so a mid-frame flush is safe.
	resourceDescriptorHeap_->Flush();

	D3D12CommandQueue *commandQueue = GetQueue(queue);
	commandQueue->ExecuteCommandLists(&list, 1);
	const uint64_t value = ++queueFenceValues_[q];
	commandQueue->Signal(queueFences_[q].get(), value);

	if (queue == QueueType::Compute)
	{
		frameResources.computeFenceValue = value;
	}
	return QueueSyncPoint{ queue, value };
}

void D3D12RenderContext::QueueWait(QueueType queue, const QueueSyncPoint &point)
{
	if (point.value == 0)
	{
		return; // nothing was ever submitted on that queue
	}
	GetQueue(queue)->Wait(queueFences_[static_cast<uint32_t>(point.queue)].get(), point.value);
}

QueueSyncPoint D3D12RenderContext::GetLastSyncPoint(QueueType queue) const
{
	return QueueSyncPoint{ queue, queueFenceValues_[static_cast<uint32_t>(queue)] };
}

void D3D12RenderContext::WaitForSyncPoint(const QueueSyncPoint &point)
{
	queueFences_[static_cast<uint32_t>(point.queue)]->Wait(point.value);
}

bool D3D12RenderContext::IsSyncPointComplete(const QueueSyncPoint &point) const
{
	return queueFences_[static_cast<uint32_t>(point.queue)]->GetCompletedValue() >= point.value;
}

void D3D12RenderContext::Present()
{
	swapchain_->Present(0U, DXGI_PRESENT_ALLOW_TEARING);
}

void D3D12RenderContext::InitialiseImgui(void *hwnd)
{
	imguiRenderer_ = std::make_unique<D3D12ImguiRenderer>(device_.get(),
														  swapchain_->GetBackBufferFormat(),
														  graphicsQueue_.get(),
														  resourceDescriptorHeap_.get(),
														  hwnd,
														  framesInFlight_);
}

void D3D12RenderContext::ImguiNewFrame()
{
	imguiRenderer_->NewFrame();
}

void D3D12RenderContext::ImguiRender()
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	imguiRenderer_->RenderUI(frameResources.graphicsCommandList.get());
}

static const wchar_t *TargetProfileForStage(PipelineShaderStage stage)
{
	switch (stage)
	{
		case PipelineShaderStage::Vertex:
			return L"vs_6_6";
		case PipelineShaderStage::Pixel:
			return L"ps_6_6";
		case PipelineShaderStage::Amplification:
			return L"as_6_6";
		case PipelineShaderStage::Mesh:
			return L"ms_6_6";
		default:
			return L"";
	}
}

// Binding a root signature leaves every root argument undefined, and each table binding now owns a
// root parameter, so point them all at the heap start first. Kernels routinely declare a texture
// they never bind on a given dispatch; this keeps that parameter defined rather than undefined.
template<typename SetTableFn>
static void DefaultInitialiseDescriptorTables(const D3D12ReflectedRootSignature &rootSignature,
											  GPUDescriptorHandle heapStart,
											  SetTableFn setTable)
{
	for (const D3D12ReflectedRootBinding &binding: rootSignature.bindings)
	{
		if (binding.isDescriptorTable)
		{
			setTable(binding.rootParameterIndex, heapStart);
		}
	}
}

void D3D12RenderContext::BeginRootParameterTracking(RootParameterTracker &tracker,
													const D3D12ReflectedRootSignature &rootSignature)
{
#ifndef NDEBUG
	tracker.rootSignature = &rootSignature;
	tracker.setMask = 0;

	// Descriptor tables are excluded: DefaultInitialiseDescriptorTables has just defined them all.
	tracker.requiredMask = 0;
	for (const D3D12ReflectedRootBinding &binding: rootSignature.bindings)
	{
		if (!binding.isDescriptorTable && binding.rootParameterIndex < 64)
		{
			tracker.requiredMask |= (1ull << binding.rootParameterIndex);
		}
	}
	if (rootSignature.rootConstantParameterIndex != kNoRootConstantParameter &&
		rootSignature.rootConstantParameterIndex < 64)
	{
		tracker.requiredMask |= (1ull << rootSignature.rootConstantParameterIndex);
	}
#else
	(void) tracker;
	(void) rootSignature;
#endif
}

void D3D12RenderContext::MarkRootParameterSet(const D3D12ReflectedRootSignature &rootSignature, uint32_t rootParameterIndex)
{
#ifndef NDEBUG
	if (rootParameterIndex >= 64)
	{
		return;
	}
	for (RootParameterTracker *tracker:
		 { &graphicsRootParameters_, &computeRootParameters_, &raytracingRootParameters_ })
	{
		if (tracker->rootSignature == &rootSignature)
		{
			tracker->setMask |= (1ull << rootParameterIndex);
			return;
		}
	}
#else
	(void) rootSignature;
	(void) rootParameterIndex;
#endif
}

void D3D12RenderContext::ValidateRootParameters(const char *callSite)
{
#ifndef NDEBUG
	const RootParameterTracker *tracker = nullptr;
	switch (lastBoundPipelineKind_)
	{
		case PipelineKind::Graphics:
			tracker = &graphicsRootParameters_;
			break;
		case PipelineKind::Compute:
			tracker = &computeRootParameters_;
			break;
		case PipelineKind::Raytracing:
			tracker = &raytracingRootParameters_;
			break;
		default:
			return;
	}

	const uint64_t missing = tracker->requiredMask & ~tracker->setMask;
	if (missing == 0)
	{
		return;
	}

	static const char *const kRangeTypeNames[] = { "t", "u", "b", "s" };
	for (const D3D12ReflectedRootBinding &binding: tracker->rootSignature->bindings)
	{
		if (binding.isDescriptorTable || binding.rootParameterIndex >= 64 ||
			(missing & (1ull << binding.rootParameterIndex)) == 0)
		{
			continue;
		}
		if (!reportedRootParameters_.emplace(tracker->rootSignature, binding.rootParameterIndex).second)
		{
			continue;
		}
		loge("{}: root descriptor '{}' ({}{}, root parameter {}) was never set - the shader will read "
			 "an undefined address",
			 callSite,
			 binding.name,
			 kRangeTypeNames[static_cast<size_t>(binding.type) % 4],
			 binding.baseShaderRegister,
			 binding.rootParameterIndex);
	}

	const uint32_t rootConstantIndex = tracker->rootSignature->rootConstantParameterIndex;
	if (rootConstantIndex != kNoRootConstantParameter && rootConstantIndex < 64 &&
		(missing & (1ull << rootConstantIndex)) != 0 &&
		reportedRootParameters_.emplace(tracker->rootSignature, rootConstantIndex).second)
	{
		loge("{}: root constants (root parameter {}) were never set", callSite, rootConstantIndex);
	}
#else
	(void) callSite;
#endif
}

// Finds a binding by predicate across whichever reflected root signature is currently bound
// (graphics/compute/raytracing all share this shape), and routes it to a descriptor-table or
// root-descriptor bind call. Used by every SetXXX/SetXXXByName overload below.
template<typename Predicate, typename SetTableFn, typename SetRootFn>
static void BindResourceByPredicate(const D3D12ReflectedRootSignature &rootSignature,
									D3D12RenderContext &context,
									ResourceHandle resource,
									Predicate predicate,
									SetTableFn setTable,
									SetRootFn setRoot,
									const char *notFoundMessage,
									bool required = true)
{
	for (const D3D12ReflectedRootBinding &binding: rootSignature.bindings)
	{
		if (!predicate(binding))
		{
			continue;
		}

		if (binding.isDescriptorTable)
		{
			const ResourceViewInfo info = context.GetResourceViewInfo(resource);
			D3D12_GPU_DESCRIPTOR_HANDLE nativeHandle = {};
			nativeHandle.ptr = static_cast<UINT64>(info.gpuDescriptorHandle);
			setTable(binding.rootParameterIndex, GPUDescriptorHandle(nativeHandle));
		}
		else
		{
			const Resource genericResource = context.GetResource(resource);
			auto *resourcePtr = static_cast<D3D12Resource *>(genericResource.ptr);
			setRoot(binding.rootParameterIndex, resourcePtr->GetResource()->GetGPUVirtualAddress());
			context.MarkRootParameterSet(rootSignature, binding.rootParameterIndex);
		}
		return;
	}

	// Name-based binds are tolerant of "not reached by this entry point" - many GI1 kernels share
	// one header declaring dozens of buffers/textures but only reflect the subset they actually use.
	if (required)
	{
		throw std::runtime_error(notFoundMessage);
	}
}

void D3D12RenderContext::SetGraphicsPipeline(PipelineHandle pipelineHandle)
{
	auto it = graphicsPipelines_.find(pipelineHandle);
	if (it != graphicsPipelines_.end())
	{
		auto &frameResources = perFrameResources_[currentFrameIndex_];
		RecordingList(frameResources)->SetGraphicsPipeline(it->second.get());
		currentGraphicsPipeline_ = it->second.get();

		lastBoundPipelineKind_ = PipelineKind::Graphics;
		BeginRootParameterTracking(graphicsRootParameters_, currentGraphicsPipeline_->GetReflectedRootSignature());

		DefaultInitialiseDescriptorTables(
				currentGraphicsPipeline_->GetReflectedRootSignature(),
				resourceDescriptorHeap_->GetGPUDescriptorHandleForHeapStart(),
				[&](uint32_t param, GPUDescriptorHandle handle)
				{ RecordingList(frameResources)->SetGraphicsDescriptorTable(param, handle); });
	}
	else
	{
		throw std::runtime_error("Invalid pipeline handle.");
	}
}

static bool ByRegister(const D3D12ReflectedRootBinding &binding, D3D12_DESCRIPTOR_RANGE_TYPE type, uint32_t shaderRegister)
{
	return binding.type == type && binding.baseShaderRegister == shaderRegister;
}

static bool ByName(const D3D12ReflectedRootBinding &binding, D3D12_DESCRIPTOR_RANGE_TYPE type, const std::string &name)
{
	return binding.type == type && binding.name == name;
}

void D3D12RenderContext::SetSRV(uint32_t shaderRegister, ResourceHandle resource)
{
	if (!currentGraphicsPipeline_)
	{
		throw std::runtime_error("SetSRV: no graphics pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentGraphicsPipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[shaderRegister](const D3D12ReflectedRootBinding &b)
			{ return ByRegister(b, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, shaderRegister); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetGraphicsDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetGraphicsRootSRV(param, va); },
			"SetSRV: no SRV binding found at the given shader register.");
}

void D3D12RenderContext::SetUAV(uint32_t shaderRegister, ResourceHandle resource)
{
	if (!currentGraphicsPipeline_)
	{
		throw std::runtime_error("SetUAV: no graphics pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentGraphicsPipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[shaderRegister](const D3D12ReflectedRootBinding &b)
			{ return ByRegister(b, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, shaderRegister); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetGraphicsDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetGraphicsRootUAV(param, va); },
			"SetUAV: no UAV binding found at the given shader register.");
}

void D3D12RenderContext::SetConstantBuffer(uint32_t shaderRegister, ResourceHandle resource)
{
	if (!currentGraphicsPipeline_)
	{
		throw std::runtime_error("SetConstantBuffer: no graphics pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentGraphicsPipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[shaderRegister](const D3D12ReflectedRootBinding &b)
			{ return ByRegister(b, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, shaderRegister); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetGraphicsDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetGraphicsRootCBV(param, va); },
			"SetConstantBuffer: no CBV binding found at the given shader register.");
}

void D3D12RenderContext::SetSRVByName(const std::string &name, ResourceHandle resource)
{
	if (!currentGraphicsPipeline_)
	{
		throw std::runtime_error("SetSRVByName: no graphics pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentGraphicsPipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[&name](const D3D12ReflectedRootBinding &b) { return ByName(b, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, name); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetGraphicsDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetGraphicsRootSRV(param, va); },
			"SetSRVByName: no SRV binding found with the given name.",
			false);
}

void D3D12RenderContext::SetUAVByName(const std::string &name, ResourceHandle resource)
{
	if (!currentGraphicsPipeline_)
	{
		throw std::runtime_error("SetUAVByName: no graphics pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentGraphicsPipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[&name](const D3D12ReflectedRootBinding &b) { return ByName(b, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, name); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetGraphicsDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetGraphicsRootUAV(param, va); },
			"SetUAVByName: no UAV binding found with the given name.",
			false);
}

void D3D12RenderContext::SetConstantBufferByName(const std::string &name, ResourceHandle resource)
{
	if (!currentGraphicsPipeline_)
	{
		throw std::runtime_error("SetConstantBufferByName: no graphics pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentGraphicsPipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[&name](const D3D12ReflectedRootBinding &b) { return ByName(b, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, name); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetGraphicsDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetGraphicsRootCBV(param, va); },
			"SetConstantBufferByName: no CBV binding found with the given name.",
			false);
}

void D3D12RenderContext::SetComputeSRV(uint32_t shaderRegister, ResourceHandle resource)
{
	if (!currentComputePipeline_)
	{
		throw std::runtime_error("SetComputeSRV: no compute pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentComputePipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[shaderRegister](const D3D12ReflectedRootBinding &b)
			{ return ByRegister(b, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, shaderRegister); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetComputeDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetComputeRootSRV(param, va); },
			"SetComputeSRV: no SRV binding found at the given shader register.");
}

void D3D12RenderContext::SetComputeUAV(uint32_t shaderRegister, ResourceHandle resource)
{
	if (!currentComputePipeline_)
	{
		throw std::runtime_error("SetComputeUAV: no compute pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentComputePipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[shaderRegister](const D3D12ReflectedRootBinding &b)
			{ return ByRegister(b, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, shaderRegister); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetComputeDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetComputeRootUAV(param, va); },
			"SetComputeUAV: no UAV binding found at the given shader register.");
}

void D3D12RenderContext::SetComputeConstantBuffer(uint32_t shaderRegister, ResourceHandle resource)
{
	if (!currentComputePipeline_)
	{
		throw std::runtime_error("SetComputeConstantBuffer: no compute pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentComputePipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[shaderRegister](const D3D12ReflectedRootBinding &b)
			{ return ByRegister(b, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, shaderRegister); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetComputeDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetComputeRootCBV(param, va); },
			"SetComputeConstantBuffer: no CBV binding found at the given shader register.");
}

void D3D12RenderContext::SetComputeSRVByName(const std::string &name, ResourceHandle resource)
{
	if (!currentComputePipeline_)
	{
		throw std::runtime_error("SetComputeSRVByName: no compute pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentComputePipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[&name](const D3D12ReflectedRootBinding &b) { return ByName(b, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, name); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetComputeDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetComputeRootSRV(param, va); },
			"SetComputeSRVByName: no SRV binding found with the given name.",
			false);
}

void D3D12RenderContext::SetComputeUAVByName(const std::string &name, ResourceHandle resource)
{
	if (!currentComputePipeline_)
	{
		throw std::runtime_error("SetComputeUAVByName: no compute pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentComputePipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[&name](const D3D12ReflectedRootBinding &b) { return ByName(b, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, name); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetComputeDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetComputeRootUAV(param, va); },
			"SetComputeUAVByName: no UAV binding found with the given name.",
			false);
}

void D3D12RenderContext::SetComputeUAVTableByName(const std::string &name, ResourceHandle firstInArray)
{
	// Binding an unbounded array table works identically to a single-element one: the root
	// parameter is the same descriptor-table type either way, and D3D12 reads however many
	// descriptors the shader actually indexes starting from the bound GPU handle.
	SetComputeUAVByName(name, firstInArray);
}

void D3D12RenderContext::SetComputeSRVTableByName(const std::string &name, ResourceHandle firstInArray)
{
	SetComputeSRVByName(name, firstInArray);
}

void D3D12RenderContext::SetUAVTableByName(const std::string &name, ResourceHandle firstInArray)
{
	SetUAVByName(name, firstInArray);
}

void D3D12RenderContext::SetComputeConstantBufferByName(const std::string &name, ResourceHandle resource)
{
	if (!currentComputePipeline_)
	{
		throw std::runtime_error("SetComputeConstantBufferByName: no compute pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentComputePipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[&name](const D3D12ReflectedRootBinding &b) { return ByName(b, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, name); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetComputeDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetComputeRootCBV(param, va); },
			"SetComputeConstantBufferByName: no CBV binding found with the given name.",
			false);
}

ResourceHandle D3D12RenderContext::GetOrCreateScalarConstantBuffer(const void *pipeline,
																   const std::string &cbufferName,
																   uint32_t sizeInBytes)
{
	const ScalarCBKey key{ pipeline, cbufferName };
	auto it = scalarConstantBuffers_.find(key);
	if (it != scalarConstantBuffers_.end())
	{
		return it->second;
	}

	const ResourceHandle handle = CreateConstantBuffer(sizeInBytes, "ScalarCB_" + cbufferName);
	scalarConstantBuffers_.emplace(key, handle);
	return handle;
}

void D3D12RenderContext::SetComputeScalarByName(const std::string &name, const void *data, uint32_t sizeInBytes)
{
	if (!currentComputePipeline_)
	{
		throw std::runtime_error("SetComputeScalarByName: no compute pipeline is currently bound.");
	}

	const auto &scalars = currentComputePipeline_->GetReflectedRootSignature().scalars;
	auto it =
			std::find_if(scalars.begin(), scalars.end(), [&name](const D3D12ReflectedScalar &s) { return s.name == name; });
	if (it == scalars.end())
	{
		throw std::runtime_error("SetComputeScalarByName: no reflected variable found with the given name.");
	}
	if (sizeInBytes > it->byteSize)
	{
		throw std::runtime_error("SetComputeScalarByName: data is larger than the reflected variable.");
	}

	const ResourceHandle cbHandle =
			GetOrCreateScalarConstantBuffer(currentComputePipeline_, it->cbufferName, it->cbufferByteSize);

	auto resIt = resources_.find(cbHandle);
	if (resIt == resources_.end() || !resIt->second.mappedData)
	{
		throw std::runtime_error("SetComputeScalarByName: scalar constant buffer is not mapped.");
	}
	std::memcpy(static_cast<uint8_t *>(resIt->second.mappedData) + it->byteOffset, data, sizeInBytes);

	SetComputeConstantBufferByName(it->cbufferName, cbHandle);
}

// Raytracing dispatches share the compute root-binding state (SetRaytracingPipeline calls
// SetComputeRootSignature under the hood), so these route through the same command-list calls as
// the compute setters above, just validated against currentRaytracingPipeline_ instead.

void D3D12RenderContext::SetRaytracingSRV(uint32_t shaderRegister, ResourceHandle resource)
{
	if (!currentRaytracingPipeline_)
	{
		throw std::runtime_error("SetRaytracingSRV: no raytracing pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentRaytracingPipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[shaderRegister](const D3D12ReflectedRootBinding &b)
			{ return ByRegister(b, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, shaderRegister); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetComputeDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetComputeRootSRV(param, va); },
			"SetRaytracingSRV: no SRV binding found at the given shader register.");
}

void D3D12RenderContext::SetRaytracingUAV(uint32_t shaderRegister, ResourceHandle resource)
{
	if (!currentRaytracingPipeline_)
	{
		throw std::runtime_error("SetRaytracingUAV: no raytracing pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentRaytracingPipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[shaderRegister](const D3D12ReflectedRootBinding &b)
			{ return ByRegister(b, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, shaderRegister); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetComputeDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetComputeRootUAV(param, va); },
			"SetRaytracingUAV: no UAV binding found at the given shader register.");
}

void D3D12RenderContext::SetRaytracingConstantBuffer(uint32_t shaderRegister, ResourceHandle resource)
{
	if (!currentRaytracingPipeline_)
	{
		throw std::runtime_error("SetRaytracingConstantBuffer: no raytracing pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentRaytracingPipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[shaderRegister](const D3D12ReflectedRootBinding &b)
			{ return ByRegister(b, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, shaderRegister); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetComputeDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetComputeRootCBV(param, va); },
			"SetRaytracingConstantBuffer: no CBV binding found at the given shader register.");
}

void D3D12RenderContext::SetRaytracingSRVByName(const std::string &name, ResourceHandle resource)
{
	if (!currentRaytracingPipeline_)
	{
		throw std::runtime_error("SetRaytracingSRVByName: no raytracing pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentRaytracingPipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[&name](const D3D12ReflectedRootBinding &b) { return ByName(b, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, name); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetComputeDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetComputeRootSRV(param, va); },
			"SetRaytracingSRVByName: no SRV binding found with the given name.",
			false);
}

void D3D12RenderContext::SetRaytracingUAVByName(const std::string &name, ResourceHandle resource)
{
	if (!currentRaytracingPipeline_)
	{
		throw std::runtime_error("SetRaytracingUAVByName: no raytracing pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentRaytracingPipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[&name](const D3D12ReflectedRootBinding &b) { return ByName(b, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, name); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetComputeDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetComputeRootUAV(param, va); },
			"SetRaytracingUAVByName: no UAV binding found with the given name.",
			false);
}

void D3D12RenderContext::SetRaytracingConstantBufferByName(const std::string &name, ResourceHandle resource)
{
	if (!currentRaytracingPipeline_)
	{
		throw std::runtime_error("SetRaytracingConstantBufferByName: no raytracing pipeline is currently bound.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	BindResourceByPredicate(
			currentRaytracingPipeline_->GetReflectedRootSignature(),
			*this,
			resource,
			[&name](const D3D12ReflectedRootBinding &b) { return ByName(b, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, name); },
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetComputeDescriptorTable(param, handle); },
			[&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS va)
			{ RecordingList(frameResources)->SetComputeRootCBV(param, va); },
			"SetRaytracingConstantBufferByName: no CBV binding found with the given name.",
			false);
}

// Raytracing dispatches share the compute root-binding state (see SetRaytracingSRV et al above),
// so this is SetComputeScalarByName's twin, validated against currentRaytracingPipeline_ instead.
void D3D12RenderContext::SetRaytracingScalarByName(const std::string &name, const void *data, uint32_t sizeInBytes)
{
	if (!currentRaytracingPipeline_)
	{
		throw std::runtime_error("SetRaytracingScalarByName: no raytracing pipeline is currently bound.");
	}

	const auto &scalars = currentRaytracingPipeline_->GetReflectedRootSignature().scalars;
	auto it =
			std::find_if(scalars.begin(), scalars.end(), [&name](const D3D12ReflectedScalar &s) { return s.name == name; });
	if (it == scalars.end())
	{
		throw std::runtime_error("SetRaytracingScalarByName: no reflected variable found with the given name.");
	}
	if (sizeInBytes > it->byteSize)
	{
		throw std::runtime_error("SetRaytracingScalarByName: data is larger than the reflected variable.");
	}

	const ResourceHandle cbHandle =
			GetOrCreateScalarConstantBuffer(currentRaytracingPipeline_, it->cbufferName, it->cbufferByteSize);

	auto resIt = resources_.find(cbHandle);
	if (resIt == resources_.end() || !resIt->second.mappedData)
	{
		throw std::runtime_error("SetRaytracingScalarByName: scalar constant buffer is not mapped.");
	}
	std::memcpy(static_cast<uint8_t *>(resIt->second.mappedData) + it->byteOffset, data, sizeInBytes);

	SetRaytracingConstantBufferByName(it->cbufferName, cbHandle);
}

void D3D12RenderContext::SetDescriptorHeaps()
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->SetDescriptorHeaps(resourceDescriptorHeap_.get());
}

void D3D12RenderContext::BeginEvent(const std::string &label)
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->BeginEvent(label.c_str());
}

void D3D12RenderContext::EndEvent()
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->EndEvent();
}

D3D12GPUProfiler *D3D12RenderContext::GetProfiler(QueueType queue) const
{
	return queue == QueueType::Compute ? computeProfiler_.get() : gpuProfiler_.get();
}

void D3D12RenderContext::BeginProfileScope(const std::string &name)
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	GetProfiler(recordingQueue_)->BeginScope(RecordingList(frameResources), name);
}

void D3D12RenderContext::EndProfileScope()
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	GetProfiler(recordingQueue_)->EndScope(RecordingList(frameResources));
}

static GPUProfileScopeStats TranslateProfileScopeStats(const D3D12GPUProfileScopeStats &native)
{
	return GPUProfileScopeStats{ native.name,	   native.lastMs, native.averageMs,  native.medianMs,
								 native.minMs, native.maxMs,	native.sampleCount };
}

std::optional<GPUProfileScopeStats> D3D12RenderContext::GetProfileScopeStats(const std::string &name) const
{
	for (const D3D12GPUProfiler *profiler: { gpuProfiler_.get(), computeProfiler_.get() })
	{
		if (const D3D12GPUProfileScopeStats *stats = profiler ? profiler->FindStats(name) : nullptr)
		{
			return TranslateProfileScopeStats(*stats);
		}
	}
	return std::nullopt;
}

std::vector<GPUProfileScopeStats> D3D12RenderContext::GetAllProfileScopeStats() const
{
	std::vector<GPUProfileScopeStats> stats;
	for (const D3D12GPUProfiler *profiler: { gpuProfiler_.get(), computeProfiler_.get() })
	{
		if (profiler)
		{
			for (const D3D12GPUProfileScopeStats &queueStats: profiler->GetAllStats())
			{
				stats.push_back(TranslateProfileScopeStats(queueStats));
			}
		}
	}
	return stats;
}

void D3D12RenderContext::ResetProfiler()
{
	for (D3D12GPUProfiler *profiler: { gpuProfiler_.get(), computeProfiler_.get() })
	{
		if (profiler)
		{
			profiler->Reset();
		}
	}
}

void D3D12RenderContext::SetRenderTargets(const Resource *renderTargets,
										  uint numRenderTargets,
										  Resource depthStencil,
										  bool readOnly)
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];

	assert(numRenderTargets <= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
	std::array<D3D12Resource *, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvResources{};
	std::array<uint32_t, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvMips{};
	for (uint i = 0; i < numRenderTargets; ++i)
	{
		assert(renderTargets[i].kind == ResourceKind::Texture);
		rtvResources[i] = static_cast<D3D12Resource *>(renderTargets[i].ptr);
		rtvMips[i] = renderTargets[i].mip;
	}

	assert(depthStencil.kind == ResourceKind::Unknown || depthStencil.kind == ResourceKind::Texture);
	D3D12Resource *dsvResource = static_cast<D3D12Resource *>(depthStencil.ptr);

	RecordingList(frameResources)
			->SetRenderTargets(numRenderTargets, rtvResources.data(), dsvResource, readOnly, rtvMips.data(), depthStencil.mip);
}

void D3D12RenderContext::ClearRenderTarget(Resource renderTarget, float clearColour[4])
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];

	assert(renderTarget.kind == ResourceKind::Texture);
	D3D12Resource *rtvResource = static_cast<D3D12Resource *>(renderTarget.ptr);

	D3D12CommandList *list = RecordingList(frameResources);
	list->ClearRenderTarget(rtvResource, clearColour, 0, nullptr, renderTarget.mip);

	// D3D12 orders a clear before later draws to the same target, but the RTX 5080 driver can let a draw's
	// writes land first in some tiles of the second MRT target; this barrier orders them explicitly.
	const D3D12_RESOURCE_DESC native = rtvResource->GetResource()->GetDesc();
	D3D12_TEXTURE_BARRIER barrier = {};
	barrier.SyncBefore = D3D12_BARRIER_SYNC_RENDER_TARGET;
	barrier.SyncAfter = D3D12_BARRIER_SYNC_RENDER_TARGET;
	barrier.AccessBefore = D3D12_BARRIER_ACCESS_RENDER_TARGET;
	barrier.AccessAfter = D3D12_BARRIER_ACCESS_RENDER_TARGET;
	barrier.LayoutBefore = D3D12_BARRIER_LAYOUT_RENDER_TARGET;
	barrier.LayoutAfter = D3D12_BARRIER_LAYOUT_RENDER_TARGET;
	barrier.pResource = rtvResource->GetResource();
	barrier.Subresources = CD3DX12_BARRIER_SUBRESOURCE_RANGE(
			renderTarget.mip, 1, 0, native.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : native.DepthOrArraySize, 0, 1);
	D3D12_BARRIER_GROUP group = {};
	group.Type = D3D12_BARRIER_TYPE_TEXTURE;
	group.NumBarriers = 1;
	group.pTextureBarriers = &barrier;
	list->SetBarriers(1, &group);
}

void D3D12RenderContext::ClearDepthStencil(Resource depthStencil, float depth, uint8_t stencil)
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];

	assert(depthStencil.kind == ResourceKind::Texture);
	D3D12Resource *dsvResource = static_cast<D3D12Resource *>(depthStencil.ptr);

	RecordingList(frameResources)
			->ClearDepthStencil(dsvResource, D3D12_CLEAR_FLAG_DEPTH, depth, stencil, 0, nullptr, depthStencil.mip);
}

void D3D12RenderContext::ClearUAVBufferUint(ResourceHandle handle, uint32_t clearValue)
{
	auto it = resources_.find(handle);
	if (it == resources_.end() || !it->second.isBuffer)
	{
		throw std::runtime_error("ClearUAVBufferUint: invalid or non-buffer resource handle.");
	}
	ResourceEntry &entry = it->second;

	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uavDesc.Buffer.NumElements = static_cast<UINT>(entry.resourcePtr->GetResource()->GetDesc().Width / 4);
	uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;

	const DescriptorHandle gpuClearHandle = resourceDescriptorHeap_->AllocateDescriptor();
	resourceDescriptorHeap_->CreateUAVAt(static_cast<uint32_t>(gpuClearHandle), entry.resourcePtr, uavDesc);
	cpuOnlyDescriptorHeap_->CreateUAVAt(static_cast<uint32_t>(gpuClearHandle), entry.resourcePtr, uavDesc);
	// The clear needs the shader visible descriptor to match now, not only after the submit's flush.
	resourceDescriptorHeap_->Flush();

	auto &frameResources = perFrameResources_[currentFrameIndex_];
	const uint32_t values[4] = { clearValue, clearValue, clearValue, clearValue };
	RecordingList(frameResources)->ClearUnorderedAccessViewUint(resourceDescriptorHeap_.get(),
																	  gpuClearHandle,
																	  cpuOnlyDescriptorHeap_.get(),
																	  gpuClearHandle,
																	  entry.resourcePtr,
																	  values);
}

void D3D12RenderContext::SetViewport(const Viewport &viewport)
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];

	const D3D12ViewPort d3dViewport = { static_cast<FLOAT>(viewport.x),
										static_cast<FLOAT>(viewport.y),
										static_cast<FLOAT>(viewport.width),
										static_cast<FLOAT>(viewport.height),
										viewport.minDepth,
										viewport.maxDepth };

	RecordingList(frameResources)->SetViewport(d3dViewport);
}

void D3D12RenderContext::SetScissorRect(const ScissorRect &scissorRect)
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];

	const D3D12Rect d3dScissorRect = { static_cast<LONG>(scissorRect.x),
									   static_cast<LONG>(scissorRect.y),
									   static_cast<LONG>(scissorRect.width),
									   static_cast<LONG>(scissorRect.height) };

	RecordingList(frameResources)->SetScissorRect(d3dScissorRect);
}

void D3D12RenderContext::SetGraphics32BitConstants(const void *data, uint32_t num32BitValues)
{
	if (!currentGraphicsPipeline_)
	{
		throw std::runtime_error("SetGraphics32BitConstants: no graphics pipeline is currently bound.");
	}
	const uint32_t rootParameterIndex =
			currentGraphicsPipeline_->GetReflectedRootSignature().rootConstantParameterIndex;
	if (rootParameterIndex == kNoRootConstantParameter)
	{
		throw std::runtime_error(
				"SetGraphics32BitConstants: bound pipeline has no g_PushConstants/pushConstants buffer.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->SetGraphics32BitConstants(rootParameterIndex, num32BitValues, data, 0);
	MarkRootParameterSet(currentGraphicsPipeline_->GetReflectedRootSignature(), rootParameterIndex);
}

static D3D12_PRIMITIVE_TOPOLOGY TranslatePrimitiveTopology(PrimitiveTopology topology)
{
	switch (topology)
	{
		case PrimitiveTopology::PointList:
			return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
		case PrimitiveTopology::LineList:
			return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
		case PrimitiveTopology::LineStrip:
			return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
		case PrimitiveTopology::TriangleList:
			return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		case PrimitiveTopology::TriangleStrip:
			return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
		default:
			return D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
	}
}

void D3D12RenderContext::SetPrimitiveTopology(PrimitiveTopology topology)
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->SetPrimitiveTopology(TranslatePrimitiveTopology(topology));
}

void D3D12RenderContext::Draw(uint vertexCount)
{
	ValidateRootParameters("Draw");
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->DrawInstanced(vertexCount, 1, 0, 0);
}

void D3D12RenderContext::DispatchMesh(uint32_t threadGroupCountX,
									  uint32_t threadGroupCountY,
									  uint32_t threadGroupCountZ)
{
	ValidateRootParameters("DispatchMesh");
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->DispatchMesh(threadGroupCountX, threadGroupCountY, threadGroupCountZ);
}

// The API agnostic enums list their values in D3D12's order, starting from D3D12's first value.
static D3D12_COMPARISON_FUNC TranslateCompareFunc(CompareFunc func)
{
	return static_cast<D3D12_COMPARISON_FUNC>(static_cast<int>(func) + D3D12_COMPARISON_FUNC_NEVER);
}

static D3D12_STENCIL_OP TranslateStencilOp(StencilOp op)
{
	return static_cast<D3D12_STENCIL_OP>(static_cast<int>(op) + D3D12_STENCIL_OP_KEEP);
}

static D3D12_BLEND_OP TranslateBlendOp(BlendOp op)
{
	return static_cast<D3D12_BLEND_OP>(static_cast<int>(op) + D3D12_BLEND_OP_ADD);
}

static D3D12_BLEND TranslateBlendFactor(BlendFactor factor)
{
	switch (factor)
	{
		case BlendFactor::Zero: return D3D12_BLEND_ZERO;
		case BlendFactor::One: return D3D12_BLEND_ONE;
		case BlendFactor::SrcColour: return D3D12_BLEND_SRC_COLOR;
		case BlendFactor::InvSrcColour: return D3D12_BLEND_INV_SRC_COLOR;
		case BlendFactor::SrcAlpha: return D3D12_BLEND_SRC_ALPHA;
		case BlendFactor::InvSrcAlpha: return D3D12_BLEND_INV_SRC_ALPHA;
		case BlendFactor::DestAlpha: return D3D12_BLEND_DEST_ALPHA;
		case BlendFactor::InvDestAlpha: return D3D12_BLEND_INV_DEST_ALPHA;
		case BlendFactor::DestColour: return D3D12_BLEND_DEST_COLOR;
		case BlendFactor::InvDestColour: return D3D12_BLEND_INV_DEST_COLOR;
		case BlendFactor::SrcAlphaSaturate: return D3D12_BLEND_SRC_ALPHA_SAT;
		case BlendFactor::ConstantFactor: return D3D12_BLEND_BLEND_FACTOR;
		case BlendFactor::InvConstantFactor: return D3D12_BLEND_INV_BLEND_FACTOR;
	}
	return D3D12_BLEND_ONE;
}

static D3D12_RENDER_TARGET_BLEND_DESC TranslateRenderTargetBlend(const RenderTargetBlendDesc &blend)
{
	D3D12_RENDER_TARGET_BLEND_DESC native = {};
	native.BlendEnable = blend.blendEnable;
	native.LogicOpEnable = FALSE;
	native.SrcBlend = TranslateBlendFactor(blend.srcBlend);
	native.DestBlend = TranslateBlendFactor(blend.destBlend);
	native.BlendOp = TranslateBlendOp(blend.blendOp);
	native.SrcBlendAlpha = TranslateBlendFactor(blend.srcBlendAlpha);
	native.DestBlendAlpha = TranslateBlendFactor(blend.destBlendAlpha);
	native.BlendOpAlpha = TranslateBlendOp(blend.blendOpAlpha);
	native.LogicOp = D3D12_LOGIC_OP_NOOP;
	native.RenderTargetWriteMask = static_cast<UINT8>(blend.writeMask); // same bits as D3D12_COLOR_WRITE_ENABLE
	return native;
}

static D3D12StencilOpDesc TranslateStencilFace(const StencilOpDesc &face)
{
	D3D12StencilOpDesc native;
	native.stencilFailOp = TranslateStencilOp(face.failOp);
	native.stencilDepthFailOp = TranslateStencilOp(face.depthFailOp);
	native.stencilPassOp = TranslateStencilOp(face.passOp);
	native.stencilFunc = TranslateCompareFunc(face.func);
	return native;
}

static D3D12PrimitiveTopology TranslateTopologyType(PrimitiveTopology topology)
{
	switch (topology)
	{
		case PrimitiveTopology::PointList: return D3D12PrimitiveTopology::POINT_LIST;
		case PrimitiveTopology::LineList: return D3D12PrimitiveTopology::LINE_LIST;
		case PrimitiveTopology::LineStrip: return D3D12PrimitiveTopology::LINE_STRIP;
		case PrimitiveTopology::TriangleList: return D3D12PrimitiveTopology::TRIANGLE_LIST;
		case PrimitiveTopology::TriangleStrip: return D3D12PrimitiveTopology::TRIANGLE_STRIP;
	}
	return D3D12PrimitiveTopology::TRIANGLE_LIST;
}

static D3D12GraphicsPipelineCreateInfo TranslateGraphicsPipelineInfo(const GraphicsPipelineCreateInfo &info)
{
	D3D12GraphicsPipelineCreateInfo native;
	native.pipelineType = info.pipelineType == GraphicsPipelineType::Mesh ? D3D12PipelineType::GRAPHICS_MESH
																		  : D3D12PipelineType::GRAPHICS_VERTEX;

	const RasterizerStateDesc &raster = info.rasterizerState;
	native.rasterizerState.fillMode = raster.fillMode == FillMode::Wireframe ? D3D12_FILL_MODE_WIREFRAME
																			 : D3D12_FILL_MODE_SOLID;
	native.rasterizerState.cullMode = raster.cullMode == CullMode::None	  ? D3D12_CULL_MODE_NONE
									  : raster.cullMode == CullMode::Front ? D3D12_CULL_MODE_FRONT
																		   : D3D12_CULL_MODE_BACK;
	native.rasterizerState.frontCounterClockwise = raster.frontCounterClockwise;
	native.rasterizerState.depthBias = raster.depthBias;
	native.rasterizerState.depthBiasClamp = raster.depthBiasClamp;
	native.rasterizerState.slopeScaledDepthBias = raster.slopeScaledDepthBias;
	native.rasterizerState.depthClipEnable = raster.depthClipEnable;
	native.rasterizerState.multisampleEnable = raster.multisampleEnable;
	native.rasterizerState.antialiasedLineEnable = raster.antialiasedLineEnable;

	const DepthStencilStateDesc &depth = info.depthStencilState;
	native.depthStencilState.depthEnable = depth.depthEnable;
	native.depthStencilState.depthWriteMask = depth.depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
	native.depthStencilState.depthFunc = TranslateCompareFunc(depth.depthFunc);
	native.depthStencilState.stencilEnable = depth.stencilEnable;
	native.depthStencilState.stencilReadMask = depth.stencilReadMask;
	native.depthStencilState.stencilWriteMask = depth.stencilWriteMask;
	native.depthStencilState.frontFace = TranslateStencilFace(depth.frontFace);
	native.depthStencilState.backFace = TranslateStencilFace(depth.backFace);

	// A non-empty per target list turns on independent blending in the wrapper.
	native.blendState.alphaToCoverageEnable = info.blendState.alphaToCoverageEnable;
	native.blendState.renderTargetBlend = TranslateRenderTargetBlend(info.blendState.renderTarget);
	for (const RenderTargetBlendDesc &blend: info.blendState.perTarget)
	{
		native.blendState.rtBlends.push_back(TranslateRenderTargetBlend(blend));
	}

	for (const InputElement &element: info.inputElements)
	{
		native.inputElements.push_back({ element.semanticName,
										 element.semanticIndex,
										 static_cast<DXGI_FORMAT>(element.format),
										 element.inputSlot,
										 element.alignedByteOffset,
										 element.classification == InputClassification::PerInstance
												 ? D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA
												 : D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,
										 element.instanceDataStepRate });
	}

	for (Format format: info.renderTargetFormats)
	{
		native.rtvFormats.push_back(static_cast<DXGI_FORMAT>(format));
	}
	native.dsvFormat = static_cast<DXGI_FORMAT>(info.depthStencilFormat);
	native.primitiveTopology = TranslateTopologyType(info.topology);
	native.sampleCount = info.sampleCount;
	native.sampleQuality = info.sampleQuality;
	return native;
}

PipelineHandle D3D12RenderContext::CreateGraphicsPipeline(const std::string &shaderPath,
														  std::span<PipelineEntryPoint> entryPoints,
														  const GraphicsPipelineCreateInfo &pipelineInfo)
{
	const std::wstring wideShaderPath(shaderPath.begin(), shaderPath.end());

	std::vector<ShaderEntryPoint> shaderEntryPoints;
	shaderEntryPoints.reserve(entryPoints.size());
	for (const auto &entryPoint: entryPoints)
	{
		shaderEntryPoints.push_back({ std::wstring(entryPoint.name.begin(), entryPoint.name.end()),
									  TargetProfileForStage(entryPoint.stage) });
	}

	ShaderCompilationResult compileResult = shaderCompiler_->CompileShaderFromFile(wideShaderPath, shaderEntryPoints);
	if (!compileResult.success)
	{
		return InvalidPipelineHandle;
	}

	auto pipeline = device_->CreateGraphicsPipeline();
	pipeline->BuildRootSignatureFromShader(compileResult);
	pipeline->BuildGraphicsPipeline(TranslateGraphicsPipelineInfo(pipelineInfo), compileResult);

	const PipelineHandle handle = AllocatePipelineHandle();
	graphicsPipelines_[handle] = std::move(pipeline);
	return handle;
}

void D3D12RenderContext::SetComputePipeline(PipelineHandle pipelineHandle)
{
	auto it = computePipelines_.find(pipelineHandle);
	if (it == computePipelines_.end())
	{
		throw std::runtime_error("Invalid pipeline handle.");
	}

	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->SetComputePipeline(it->second.get());
	currentComputePipeline_ = it->second.get();

	lastBoundPipelineKind_ = PipelineKind::Compute;
	BeginRootParameterTracking(computeRootParameters_, currentComputePipeline_->GetReflectedRootSignature());

	DefaultInitialiseDescriptorTables(
			currentComputePipeline_->GetReflectedRootSignature(),
			resourceDescriptorHeap_->GetGPUDescriptorHandleForHeapStart(),
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetComputeDescriptorTable(param, handle); });
}

void D3D12RenderContext::Dispatch(uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ)
{
	ValidateRootParameters("Dispatch");
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->Dispatch(threadGroupCountX, threadGroupCountY, threadGroupCountZ);
}

void D3D12RenderContext::SetCompute32BitConstants(const void *data, uint32_t num32BitValues)
{
	if (!currentComputePipeline_)
	{
		throw std::runtime_error("SetCompute32BitConstants: no compute pipeline is currently bound.");
	}
	const uint32_t rootParameterIndex = currentComputePipeline_->GetReflectedRootSignature().rootConstantParameterIndex;
	if (rootParameterIndex == kNoRootConstantParameter)
	{
		throw std::runtime_error(
				"SetCompute32BitConstants: bound pipeline has no g_PushConstants/pushConstants buffer.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->SetCompute32BitConstants(rootParameterIndex, num32BitValues, data, 0);
	MarkRootParameterSet(currentComputePipeline_->GetReflectedRootSignature(), rootParameterIndex);
}

void D3D12RenderContext::SetRaytracing32BitConstants(const void *data, uint32_t num32BitValues)
{
	if (!currentRaytracingPipeline_)
	{
		throw std::runtime_error("SetRaytracing32BitConstants: no raytracing pipeline is currently bound.");
	}
	const uint32_t rootParameterIndex =
			currentRaytracingPipeline_->GetReflectedRootSignature().rootConstantParameterIndex;
	if (rootParameterIndex == kNoRootConstantParameter)
	{
		throw std::runtime_error(
				"SetRaytracing32BitConstants: bound pipeline has no g_PushConstants/pushConstants buffer.");
	}
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->SetCompute32BitConstants(rootParameterIndex, num32BitValues, data, 0);
	MarkRootParameterSet(currentRaytracingPipeline_->GetReflectedRootSignature(), rootParameterIndex);
}

PipelineHandle D3D12RenderContext::CreateComputePipeline(const std::string &shaderPath,
														 const std::string &entryPoint,
														 const std::vector<std::string> &defines,
														 bool allowClusteredGeometry)
{
	const std::wstring wideShaderPath(shaderPath.begin(), shaderPath.end());
	const std::wstring wideEntryPoint(entryPoint.begin(), entryPoint.end());

	// CompileShaderFromFile turns any argument not starting with '-'/'/' into a preprocessor define.
	std::vector<std::wstring> arguments;
	arguments.reserve(defines.size());
	for (const std::string &define: defines)
	{
		arguments.emplace_back(define.begin(), define.end());
	}

	const ShaderEntryPoint shaderEntryPoint{ wideEntryPoint, L"cs_6_6" };
	ShaderCompilationResult compileResult =
			shaderCompiler_->CompileShaderFromFile(wideShaderPath,
												   std::span<const ShaderEntryPoint>(&shaderEntryPoint, 1),
												   arguments);
	if (!compileResult.success)
	{
		return InvalidPipelineHandle;
	}

	auto pipeline = device_->CreateComputePipeline();
	pipeline->BuildRootSignatureFromShader(compileResult);
	pipeline->BuildComputePipeline(compileResult, allowClusteredGeometry && SupportsClusterAccelerationStructures());

	const PipelineHandle handle = AllocatePipelineHandle();
	computePipelines_[handle] = std::move(pipeline);
	return handle;
}

void D3D12RenderContext::SetRaytracingPipeline(PipelineHandle pipelineHandle)
{
	auto it = raytracingPipelines_.find(pipelineHandle);
	if (it == raytracingPipelines_.end())
	{
		throw std::runtime_error("Invalid pipeline handle.");
	}

	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->SetRaytracingPipeline(it->second.get());
	currentRaytracingPipeline_ = it->second.get();

	lastBoundPipelineKind_ = PipelineKind::Raytracing;
	BeginRootParameterTracking(raytracingRootParameters_, currentRaytracingPipeline_->GetReflectedRootSignature());

	// A raytracing pipeline binds its global root signature on the compute interface.
	DefaultInitialiseDescriptorTables(
			currentRaytracingPipeline_->GetReflectedRootSignature(),
			resourceDescriptorHeap_->GetGPUDescriptorHandleForHeapStart(),
			[&](uint32_t param, GPUDescriptorHandle handle)
			{ RecordingList(frameResources)->SetComputeDescriptorTable(param, handle); });
}

PipelineHandle D3D12RenderContext::AllocatePipelineHandle()
{
	if (!freePipelineHandles_.empty())
	{
		const PipelineHandle handle = freePipelineHandles_.back();
		freePipelineHandles_.pop_back();
		return handle;
	}
	if (nextPipelineHandle_ == std::numeric_limits<PipelineHandle>::max())
	{
		throw std::runtime_error("Out of pipeline handles: destroy pipelines that are no longer used.");
	}
	return nextPipelineHandle_++;
}

void D3D12RenderContext::DestroyPipeline(PipelineHandle pipelineHandle)
{
	// The pipeline, its root signature, and whether it is the one bound, whichever kind it is.
	const void *pipeline = nullptr;
	const D3D12ReflectedRootSignature *rootSignature = nullptr;
	bool bound = false;
	if (auto it = graphicsPipelines_.find(pipelineHandle); it != graphicsPipelines_.end())
	{
		pipeline = it->second.get();
		rootSignature = &it->second->GetReflectedRootSignature();
		bound = currentGraphicsPipeline_ == it->second.get();
		if (bound)
		{
			currentGraphicsPipeline_ = nullptr;
			graphicsRootParameters_ = {};
		}
	}
	else if (auto cit = computePipelines_.find(pipelineHandle); cit != computePipelines_.end())
	{
		pipeline = cit->second.get();
		rootSignature = &cit->second->GetReflectedRootSignature();
		bound = currentComputePipeline_ == cit->second.get();
		if (bound)
		{
			currentComputePipeline_ = nullptr;
			computeRootParameters_ = {};
		}
	}
	else if (auto rit = raytracingPipelines_.find(pipelineHandle); rit != raytracingPipelines_.end())
	{
		pipeline = rit->second.get();
		rootSignature = &rit->second->GetReflectedRootSignature();
		bound = currentRaytracingPipeline_ == rit->second.get();
		if (bound)
		{
			currentRaytracingPipeline_ = nullptr;
			raytracingRootParameters_ = {};
		}
	}
	else
	{
		return;
	}
	if (bound)
	{
		lastBoundPipelineKind_ = PipelineKind::None;
	}

	// Keyed by address, which a later pipeline may reuse: a stale entry would hand it a buffer of the wrong size.
	std::erase_if(scalarConstantBuffers_,
				  [&](const auto &entry)
				  {
					  if (entry.first.pipeline != pipeline)
					  {
						  return false;
					  }
					  DestroyResource(entry.second);
					  return true;
				  });
	std::erase_if(reportedRootParameters_, [&](const auto &entry) { return entry.first == rootSignature; });

	graphicsPipelines_.erase(pipelineHandle);
	computePipelines_.erase(pipelineHandle);
	raytracingPipelines_.erase(pipelineHandle);
	freePipelineHandles_.push_back(pipelineHandle);
}

PipelineHandle D3D12RenderContext::CreateRaytracingPipeline(const std::string &shaderPath,
															const RaytracingPipelineDesc &pipelineDesc)
{
	const std::wstring wideShaderPath(shaderPath.begin(), shaderPath.end());

	// CompileShaderFromFile turns any argument not starting with '-'/'/' into a preprocessor define.
	std::vector<std::wstring> arguments;
	arguments.reserve(pipelineDesc.defines.size());
	for (const std::string &define: pipelineDesc.defines)
	{
		arguments.emplace_back(define.begin(), define.end());
	}

	// Slang only emits the entry points it is given, so every export (raygen/miss/hit/...) is
	// passed as an entry point of the library profile; they are all linked into one DXIL library.
	const std::wstring profile(pipelineDesc.profile.begin(), pipelineDesc.profile.end());
	std::vector<ShaderEntryPoint> shaderEntryPoints;
	shaderEntryPoints.reserve(pipelineDesc.exports.size());
	for (const auto &exportName: pipelineDesc.exports)
	{
		shaderEntryPoints.push_back({ std::wstring(exportName.begin(), exportName.end()), profile });
	}

	ShaderCompilationResult compileResult =
			shaderCompiler_->CompileShaderFromFile(wideShaderPath, shaderEntryPoints, arguments);
	if (!compileResult.success)
	{
		return InvalidPipelineHandle;
	}

	auto pipeline = device_->CreateRaytracingPipeline();
	pipeline->BuildRootSignatureFromShader(compileResult);

	D3D12RaytracingPipelineCreateInfo info;
	info.exports.reserve(pipelineDesc.exports.size());
	for (const auto &exportName: pipelineDesc.exports)
	{
		info.exports.emplace_back(exportName.begin(), exportName.end());
	}

	info.hitGroups.reserve(pipelineDesc.hitGroups.size());
	for (const auto &hitGroup: pipelineDesc.hitGroups)
	{
		D3D12RaytracingHitGroupDesc nativeHitGroup;
		nativeHitGroup.hitGroupExport = std::wstring(hitGroup.hitGroupExport.begin(), hitGroup.hitGroupExport.end());
		nativeHitGroup.closestHitExport =
				std::wstring(hitGroup.closestHitExport.begin(), hitGroup.closestHitExport.end());
		nativeHitGroup.anyHitExport = std::wstring(hitGroup.anyHitExport.begin(), hitGroup.anyHitExport.end());
		nativeHitGroup.intersectionExport =
				std::wstring(hitGroup.intersectionExport.begin(), hitGroup.intersectionExport.end());
		info.hitGroups.push_back(std::move(nativeHitGroup));
	}

	info.maxPayloadSizeInBytes = pipelineDesc.maxPayloadSizeInBytes;
	info.maxAttributeSizeInBytes = pipelineDesc.maxAttributeSizeInBytes;
	info.maxTraceRecursionDepth = pipelineDesc.maxTraceRecursionDepth;
	info.allowOpacityMicromaps = pipelineDesc.allowOpacityMicromaps;
	info.allowClusteredGeometry = pipelineDesc.allowClusteredGeometry && SupportsClusterAccelerationStructures();

	pipeline->BuildRaytracingPipeline(info, compileResult);

	const PipelineHandle handle = AllocatePipelineHandle();
	raytracingPipelines_[handle] = std::move(pipeline);
	return handle;
}

ShaderExecutionReorderingSupport D3D12RenderContext::GetShaderExecutionReorderingSupport() const
{
	return { device_->SupportsShaderExecutionReordering(), device_->ShaderExecutionReorderingActuallyReorders() };
}

bool D3D12RenderContext::SupportsOpacityMicromaps() const
{
	return device_->SupportsOpacityMicromaps();
}

namespace
{
	GPUMemoryUsage ToMemoryUsage(const D3D12MA::Statistics &stats)
	{
		return { stats.BlockCount, stats.AllocationCount, stats.BlockBytes, stats.AllocationBytes };
	}

	GPUMemorySegment ToMemorySegment(const D3D12MA::Budget &budget)
	{
		return { ToMemoryUsage(budget.Stats), budget.UsageBytes, budget.BudgetBytes };
	}
} // namespace

GPUMemoryStats D3D12RenderContext::GetMemoryStats() const
{
	D3D12MA::Allocator *allocator = device_->GetMemoryAllocator().Get();

	D3D12MA::Budget local = {};
	D3D12MA::Budget nonLocal = {};
	allocator->GetBudget(&local, &nonLocal);

	GPUMemoryStats stats;
	stats.unifiedMemory = allocator->IsUMA();
	stats.local = ToMemorySegment(local);
	stats.nonLocal = ToMemorySegment(nonLocal);
	return stats;
}

ShaderTableHandle D3D12RenderContext::CreateShaderTable(PipelineHandle raytracingPipeline)
{
	auto it = raytracingPipelines_.find(raytracingPipeline);
	if (it == raytracingPipelines_.end())
	{
		throw std::runtime_error("CreateShaderTable: invalid raytracing pipeline handle.");
	}

	ShaderTableHandle handle;
	if (!freeShaderTableHandles_.empty())
	{
		handle = freeShaderTableHandles_.back();
		freeShaderTableHandles_.pop_back();
	}
	else if (nextShaderTableHandle_ == std::numeric_limits<ShaderTableHandle>::max())
	{
		throw std::runtime_error("Out of shader table handles: destroy shader tables that are no longer used.");
	}
	else
	{
		handle = nextShaderTableHandle_++;
	}
	shaderTables_[handle] = std::make_unique<D3D12ShaderTable>(device_.get(), it->second.get());
	return handle;
}

void D3D12RenderContext::DestroyShaderTable(ShaderTableHandle table)
{
	if (shaderTables_.erase(table) != 0)
	{
		freeShaderTableHandles_.push_back(table);
	}
}

void D3D12RenderContext::AddRayGenShaderRecord(ShaderTableHandle table, const std::string &exportName)
{
	auto it = shaderTables_.find(table);
	if (it == shaderTables_.end())
	{
		throw std::runtime_error("Invalid shader table handle.");
	}
	it->second->AddRayGenRecord(D3D12ShaderTableRecord{ std::wstring(exportName.begin(), exportName.end()), {} });
}

void D3D12RenderContext::AddMissShaderRecord(ShaderTableHandle table, const std::string &exportName)
{
	auto it = shaderTables_.find(table);
	if (it == shaderTables_.end())
	{
		throw std::runtime_error("Invalid shader table handle.");
	}
	it->second->AddMissRecord(D3D12ShaderTableRecord{ std::wstring(exportName.begin(), exportName.end()), {} });
}

void D3D12RenderContext::AddHitGroupShaderRecord(ShaderTableHandle table, const std::string &exportName)
{
	auto it = shaderTables_.find(table);
	if (it == shaderTables_.end())
	{
		throw std::runtime_error("Invalid shader table handle.");
	}
	it->second->AddHitGroupRecord(D3D12ShaderTableRecord{ std::wstring(exportName.begin(), exportName.end()), {} });
}

void D3D12RenderContext::BuildShaderTable(ShaderTableHandle table)
{
	auto it = shaderTables_.find(table);
	if (it == shaderTables_.end())
	{
		throw std::runtime_error("Invalid shader table handle.");
	}
	it->second->Build();
}

void D3D12RenderContext::DispatchRays(ShaderTableHandle table, uint32_t width, uint32_t height, uint32_t depth)
{
	ValidateRootParameters("DispatchRays");

	auto it = shaderTables_.find(table);
	if (it == shaderTables_.end())
	{
		throw std::runtime_error("Invalid shader table handle.");
	}

	D3D12ShaderTable &shaderTable = *it->second;

	D3D12_DISPATCH_RAYS_DESC desc = {};
	desc.RayGenerationShaderRecord = shaderTable.GetRayGenRange();
	desc.MissShaderTable = shaderTable.GetMissRange();
	desc.HitGroupTable = shaderTable.GetHitGroupRange();
	desc.Width = width;
	desc.Height = height;
	desc.Depth = depth;

	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->DispatchRays(desc);
}

void D3D12RenderContext::SubmitComputeAndWait(const std::function<void(D3D12CommandList &)> &record)
{
	std::unique_ptr<D3D12CommandList> cmdList = device_->CreateCommandList(D3D12CommandListType::Compute);
	std::unique_ptr<D3D12Fence> fence = device_->CreateFence(0);
	cmdList->SetName("BuildAccelerationStructures");
	cmdList->BeginCommandList();
	record(*cmdList);
	cmdList->EndCommandList();
	D3D12CommandList *cmds[] = { cmdList.get() };
	const D3D12SubmitSyncInfo syncInfo = { .fence = fence.get(), .signalValue = 1 };
	computeQueue_->ExecuteCommandLists(cmds, 1, syncInfo);
	fence->Wait(1);
}

AccelerationStructureHandle D3D12RenderContext::CreateOpacityMicromapArray(std::span<const uint8_t> data,
																		   std::span<const OpacityMicromap> micromaps)
{
	if (!device_->SupportsOpacityMicromaps())
	{
		throw std::runtime_error("CreateOpacityMicromapArray: the device has no opacity micromaps.");
	}

	std::vector<D3D12_RAYTRACING_OPACITY_MICROMAP_DESC> descs(micromaps.size());
	for (size_t i = 0; i < micromaps.size(); ++i)
	{
		descs[i].ByteOffset = micromaps[i].byteOffset;
		descs[i].SubdivisionLevel = micromaps[i].subdivisionLevel;
		descs[i].Format = micromaps[i].states == 2 ? D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT_OC1_2_STATE
												   : D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT_OC1_4_STATE;
	}
	auto array = std::make_unique<D3D12OpacityMicromapArray>(device_.get(), data, descs);
	const uint64_t uncompactedBytes = array->GetResultSize();

	std::unique_ptr<D3D12Resource> scratch = device_->CreateAccelerationStructureBuffer(
			std::max<uint64_t>(array->GetScratchSize(), D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT),
			true);
	std::unique_ptr<D3D12Resource> size = device_->CreateAccelerationStructureBuffer(sizeof(uint64_t), true);
	D3D12_RESOURCE_DESC1 readbackDesc = {};
	readbackDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	readbackDesc.Width = sizeof(uint64_t);
	readbackDesc.Height = 1;
	readbackDesc.DepthOrArraySize = 1;
	readbackDesc.MipLevels = 1;
	readbackDesc.Format = DXGI_FORMAT_UNKNOWN;
	readbackDesc.SampleDesc = { 1, 0 };
	readbackDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	std::unique_ptr<D3D12Buffer> readback =
			device_->CreateBuffer(readbackDesc, D3D12_HEAP_TYPE_READBACK, D3D12_BARRIER_LAYOUT_UNDEFINED);

	SubmitComputeAndWait(
			[&](D3D12CommandList &cmdList)
			{
				array->Build(&cmdList,
							 scratch->GetResource()->GetGPUVirtualAddress(),
							 size->GetResource()->GetGPUVirtualAddress());
				cmdList.SetGlobalBarrier(D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE |
												 D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO,
										 D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
										 D3D12_BARRIER_SYNC_COPY,
										 D3D12_BARRIER_ACCESS_COPY_SOURCE);
				cmdList.CopyBufferRegion(readback.get(), 0, size.get(), 0, sizeof(uint64_t));
			});

	uint64_t compactedSize = 0;
	readback->Map(0, { 0, sizeof(uint64_t) });
	std::memcpy(&compactedSize, readback->GetMappedData(), sizeof(uint64_t));
	readback->Unmap();
	if (compactedSize > 0 && compactedSize < array->GetResultSize())
	{
		SubmitComputeAndWait([&](D3D12CommandList &cmdList) { array->Compact(&cmdList, compactedSize); });
	}
	array->ReleaseBuildResources();

	logi("Built an opacity micromap array of {} OMM(s) from {:.1f} MB of states: {:.1f} MB compacted from {:.1f} MB",
		 micromaps.size(),
		 data.size() / (1024.0 * 1024.0),
		 array->GetResultSize() / (1024.0 * 1024.0),
		 uncompactedBytes / (1024.0 * 1024.0));

	AccelerationStructureEntry entry;
	entry.kind = AccelerationStructureKind::OpacityMicromapArray;
	entry.opacityMicromaps = std::move(array);

	const AccelerationStructureHandle handle = nextAccelerationStructureHandle_++;
	accelerationStructures_[handle] = std::move(entry);
	return handle;
}

AccelerationStructureHandle D3D12RenderContext::CreateBLAS(std::span<const BLASGeometry> geometries)
{
	if (geometries.empty())
	{
		throw std::runtime_error("CreateBLAS: no geometries.");
	}
	std::vector<D3D12BLASGeometryDesc> nativeGeometries;
	nativeGeometries.reserve(geometries.size());
	for (const BLASGeometry &geometry: geometries)
	{
		auto vertexIt = resources_.find(geometry.vertexBuffer);
		auto indexIt = resources_.find(geometry.indexBuffer);
		if (vertexIt == resources_.end() || indexIt == resources_.end())
		{
			throw std::runtime_error("CreateBLAS: invalid vertex or index buffer handle.");
		}

		D3D12BLASGeometryDesc nativeGeometry;
		nativeGeometry.vertexBufferVA =
				vertexIt->second.resourcePtr->GetResource()->GetGPUVirtualAddress() + geometry.vertexBufferOffset;
		nativeGeometry.vertexCount = geometry.vertexCount;
		nativeGeometry.vertexStride = geometry.vertexStride;
		nativeGeometry.indexBufferVA =
				indexIt->second.resourcePtr->GetResource()->GetGPUVirtualAddress() + geometry.indexBufferOffset;
		nativeGeometry.indexCount = geometry.indexCount;
		nativeGeometry.indexFormat = DXGI_FORMAT_R32_UINT;
		nativeGeometry.isOpaque = geometry.isOpaque;
		nativeGeometry.noDuplicateAnyHit = geometry.noDuplicateAnyHit;
		if (geometry.opacityMicromapIndexBuffer != InvalidResourceHandle)
		{
			auto ommIndexIt = resources_.find(geometry.opacityMicromapIndexBuffer);
			if (ommIndexIt == resources_.end())
			{
				throw std::runtime_error("CreateBLAS: invalid opacity micromap index buffer handle.");
			}
			nativeGeometry.opacityMicromapIndexBufferVA =
					ommIndexIt->second.resourcePtr->GetResource()->GetGPUVirtualAddress() +
					geometry.opacityMicromapIndexBufferOffset;
			// No array is fine when every index is a special one.
			if (geometry.opacityMicromapArray != InvalidAccelerationStructureHandle)
			{
				auto arrayIt = accelerationStructures_.find(geometry.opacityMicromapArray);
				if (arrayIt == accelerationStructures_.end() ||
					arrayIt->second.kind != AccelerationStructureKind::OpacityMicromapArray)
				{
					throw std::runtime_error("CreateBLAS: invalid opacity micromap array handle.");
				}
				nativeGeometry.opacityMicromapArrayVA = arrayIt->second.opacityMicromaps->GetGPUVirtualAddress();
			}
		}
		nativeGeometries.push_back(nativeGeometry);
	}

	AccelerationStructureEntry entry;
	entry.kind = AccelerationStructureKind::BLAS;
	entry.blas = std::make_unique<D3D12BottomLevelAS>(device_.get(), nativeGeometries);

	const AccelerationStructureHandle handle = nextAccelerationStructureHandle_++;
	accelerationStructures_[handle] = std::move(entry);
	return handle;
}

std::vector<D3D12TLASInstanceDesc> D3D12RenderContext::ToNativeTLASInstances(std::span<const TLASInstance> instances) const
{
	std::vector<D3D12TLASInstanceDesc> nativeInstances;
	nativeInstances.reserve(instances.size());

	for (const TLASInstance &instance: instances)
	{
		auto blasIt = accelerationStructures_.find(instance.blas);
		if (blasIt == accelerationStructures_.end() || blasIt->second.kind != AccelerationStructureKind::BLAS)
		{
			throw std::runtime_error("TLAS instance list: invalid BLAS handle.");
		}

		D3D12TLASInstanceDesc nativeInstance;
		nativeInstance.blasAddress = blasIt->second.blas->GetGPUVirtualAddress();
		std::memcpy(nativeInstance.transform, instance.transform, sizeof(nativeInstance.transform));
		nativeInstance.instanceID = instance.instanceID;
		nativeInstance.instanceMask = instance.instanceMask;
		nativeInstance.hitGroupIndex = instance.hitGroupIndex;
		nativeInstance.flags = static_cast<D3D12_RAYTRACING_INSTANCE_FLAGS>(instance.flags);
		nativeInstances.push_back(nativeInstance);
	}
	return nativeInstances;
}

AccelerationStructureHandle D3D12RenderContext::CreateTLAS(std::span<const TLASInstance> instances)
{
	AccelerationStructureEntry entry;
	entry.kind = AccelerationStructureKind::TLAS;
	entry.tlas = std::make_unique<D3D12TopLevelAS>(device_.get(), ToNativeTLASInstances(instances));

	const AccelerationStructureHandle handle = nextAccelerationStructureHandle_++;
	accelerationStructures_[handle] = std::move(entry);
	return handle;
}

void D3D12RenderContext::UpdateTLAS(AccelerationStructureHandle handle, std::span<const TLASInstance> instances)
{
	auto it = accelerationStructures_.find(handle);
	if (it == accelerationStructures_.end() || it->second.kind != AccelerationStructureKind::TLAS)
	{
		throw std::runtime_error("UpdateTLAS: handle does not refer to a TLAS.");
	}

	D3D12TopLevelAS &tlas = *it->second.tlas;
	tlas.SetInstances(ToNativeTLASInstances(instances), currentFrameIndex_, framesInFlight_);
	tlas.Build(perFrameResources_[currentFrameIndex_].graphicsCommandList.get());
}

void D3D12RenderContext::BuildAccelerationStructure(AccelerationStructureHandle handle)
{
	auto it = accelerationStructures_.find(handle);
	if (it == accelerationStructures_.end())
	{
		throw std::runtime_error("Invalid acceleration structure handle.");
	}

	auto &frameResources = perFrameResources_[currentFrameIndex_];
	AccelerationStructureEntry &entry = it->second;
	if (entry.kind == AccelerationStructureKind::BLAS)
	{
		entry.blas->Build(RecordingList(frameResources));
	}
	else if (entry.kind == AccelerationStructureKind::TLAS)
	{
		entry.tlas->Build(RecordingList(frameResources));
	}
	else
	{
		throw std::runtime_error("BuildAccelerationStructure: opacity micromap arrays and partitioned TLASes are built "
								 "when created.");
	}
}

void D3D12RenderContext::BuildCompactedBLASes(std::span<const AccelerationStructureHandle> handles)
{
	// Builds run side by side while their scratch fits in a pool this big, then wait for each other.
	constexpr uint64_t kScratchPoolBytes = 64ull * 1024 * 1024;

	std::vector<D3D12BottomLevelAS *> blases;
	blases.reserve(handles.size());
	uint64_t largestScratch = 0;
	uint64_t totalScratch = 0;
	uint64_t uncompactedBytes = 0;
	for (AccelerationStructureHandle handle: handles)
	{
		auto it = accelerationStructures_.find(handle);
		if (it == accelerationStructures_.end() || it->second.kind != AccelerationStructureKind::BLAS)
		{
			throw std::runtime_error("BuildCompactedBLASes: invalid BLAS handle.");
		}
		D3D12BottomLevelAS *blas = it->second.blas.get();
		blases.push_back(blas);
		const uint64_t scratch = AlignUp(blas->GetScratchSize(), D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
		largestScratch = std::max(largestScratch, scratch);
		totalScratch += scratch;
		uncompactedBytes += blas->GetResultSize();
	}
	if (blases.empty())
	{
		return;
	}

	const uint64_t poolBytes = std::max(largestScratch, std::min(totalScratch, kScratchPoolBytes));
	std::unique_ptr<D3D12Resource> scratchPool = device_->CreateAccelerationStructureBuffer(poolBytes, true);
	scratchPool->SetName(L"BLASScratchPool");

	// One UINT64 compacted size per BLAS, which the builds write and the CPU reads back.
	const uint64_t sizesBytes = blases.size() * sizeof(uint64_t);
	std::unique_ptr<D3D12Resource> sizes = device_->CreateAccelerationStructureBuffer(sizesBytes, true);
	D3D12_RESOURCE_DESC1 readbackDesc = {};
	readbackDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	readbackDesc.Width = sizesBytes;
	readbackDesc.Height = 1;
	readbackDesc.DepthOrArraySize = 1;
	readbackDesc.MipLevels = 1;
	readbackDesc.Format = DXGI_FORMAT_UNKNOWN;
	readbackDesc.SampleDesc = { 1, 0 };
	readbackDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	std::unique_ptr<D3D12Buffer> readback =
			device_->CreateBuffer(readbackDesc, D3D12_HEAP_TYPE_READBACK, D3D12_BARRIER_LAYOUT_UNDEFINED);

	SubmitComputeAndWait(
			[&](D3D12CommandList &cmdList)
			{
				const D3D12_GPU_VIRTUAL_ADDRESS poolAddress = scratchPool->GetResource()->GetGPUVirtualAddress();
				const D3D12_GPU_VIRTUAL_ADDRESS sizesAddress = sizes->GetResource()->GetGPUVirtualAddress();
				uint64_t poolOffset = 0;
				for (size_t i = 0; i < blases.size(); ++i)
				{
					const uint64_t scratch =
							AlignUp(blases[i]->GetScratchSize(), D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
					if (poolOffset + scratch > poolBytes)
					{
						// The builds so far are done with their scratch before the next ones reuse it.
						cmdList.SetGlobalBarrier(D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE,
												 D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
												 D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE,
												 D3D12_BARRIER_ACCESS_UNORDERED_ACCESS);
						poolOffset = 0;
					}
					blases[i]->Build(&cmdList, poolAddress + poolOffset, sizesAddress + i * sizeof(uint64_t));
					poolOffset += scratch;
				}

				cmdList.SetGlobalBarrier(D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE |
												 D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO,
										 D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
										 D3D12_BARRIER_SYNC_COPY,
										 D3D12_BARRIER_ACCESS_COPY_SOURCE);
				cmdList.CopyBufferRegion(readback.get(), 0, sizes.get(), 0, sizesBytes);
			});

	std::vector<uint64_t> compactedSizes(blases.size());
	readback->Map(0, { 0, sizesBytes });
	std::memcpy(compactedSizes.data(), readback->GetMappedData(), sizesBytes);
	readback->Unmap();

	// The builds finished with the last submission, so each BLAS can be copied out in its compacted size.
	uint64_t compactedBytes = 0;
	SubmitComputeAndWait(
			[&](D3D12CommandList &cmdList)
			{
				for (size_t i = 0; i < blases.size(); ++i)
				{
					if (compactedSizes[i] > 0 && compactedSizes[i] < blases[i]->GetResultSize())
					{
						blases[i]->Compact(&cmdList, compactedSizes[i]);
					}
					compactedBytes += blases[i]->GetResultSize();
				}
			});
	for (D3D12BottomLevelAS *blas: blases)
	{
		blas->ReleaseUncompacted();
	}

	logi("Built {} BLAS(es): {:.1f} MB compacted from {:.1f} MB, {:.1f} MB of shared scratch (was {:.1f} MB)",
		 blases.size(),
		 compactedBytes / (1024.0 * 1024.0),
		 uncompactedBytes / (1024.0 * 1024.0),
		 poolBytes / (1024.0 * 1024.0),
		 totalScratch / (1024.0 * 1024.0));
}

ResourceHandle D3D12RenderContext::GetAccelerationStructureSRV(AccelerationStructureHandle handle)
{
	auto it = accelerationStructures_.find(handle);
	if (it == accelerationStructures_.end() || TopLevelResource(it->second) == nullptr)
	{
		throw std::runtime_error("GetAccelerationStructureSRV: handle does not refer to a TLAS.");
	}

	AccelerationStructureEntry &entry = it->second;
	if (entry.srvResourceHandle != InvalidResourceHandle)
	{
		return entry.srvResourceHandle;
	}

	const DescriptorHandle descriptorIndex =
			resourceDescriptorHeap_->CreateAccelerationStructureSRV(TopLevelAddress(entry));

	const ResourceHandle resourceHandle = nextResourceHandle_++;
	ResourceEntry &resourceEntry = resources_[resourceHandle];
	resourceEntry.resourcePtr = TopLevelResource(entry);
	resourceEntry.isBuffer = true;
	resourceEntry.descriptorIndex = descriptorIndex;
	resourceEntry.currentLayout = ResourceLayout::Undefined;
	resourceEntry.currentSync = ResourceSync::Raytracing;
	resourceEntry.currentAccess = ResourceAccess::RaytracingAccelerationStructureRead;

	entry.srvResourceHandle = resourceHandle;
	return resourceHandle;
}

TLASBuildSizes D3D12RenderContext::GetTLASBuildSizes(AccelerationStructureHandle handle) const
{
	auto it = accelerationStructures_.find(handle);
	if (it == accelerationStructures_.end() || it->second.kind != AccelerationStructureKind::TLAS)
	{
		throw std::runtime_error("GetTLASBuildSizes: handle does not refer to a TLAS.");
	}
	return { it->second.tlas->GetResultSize(), it->second.tlas->GetScratchSize() };
}

void D3D12RenderContext::BuildTLASInto(AccelerationStructureHandle handle,
									   ResourceHandle destination,
									   ResourceHandle scratch,
									   std::span<const TLASInstance> instances)
{
	auto it = accelerationStructures_.find(handle);
	if (it == accelerationStructures_.end() || it->second.kind != AccelerationStructureKind::TLAS)
	{
		throw std::runtime_error("BuildTLASInto: handle does not refer to a TLAS.");
	}
	auto destinationIt = resources_.find(destination);
	auto scratchIt = resources_.find(scratch);
	if (destinationIt == resources_.end() || scratchIt == resources_.end() || !destinationIt->second.isBuffer ||
		!scratchIt->second.isBuffer)
	{
		throw std::runtime_error("BuildTLASInto: the destination and scratch must be buffers.");
	}

	D3D12TopLevelAS &tlas = *it->second.tlas;
	ID3D12Resource *destinationResource = destinationIt->second.resourcePtr->GetResource();
	ID3D12Resource *scratchResource = scratchIt->second.resourcePtr->GetResource();
	if (destinationResource->GetDesc().Width < tlas.GetResultSize() ||
		scratchResource->GetDesc().Width < tlas.GetScratchSize())
	{
		throw std::runtime_error("BuildTLASInto: a buffer is smaller than GetTLASBuildSizes asks for.");
	}
	if (!instances.empty())
	{
		tlas.SetInstances(ToNativeTLASInstances(instances), currentFrameIndex_, framesInFlight_);
	}
	tlas.Build(RecordingList(perFrameResources_[currentFrameIndex_]),
			   destinationResource->GetGPUVirtualAddress(),
			   scratchResource->GetGPUVirtualAddress());
}

ResourceHandle D3D12RenderContext::GetAccelerationStructureResource(AccelerationStructureHandle handle)
{
	auto it = accelerationStructures_.find(handle);
	if (it == accelerationStructures_.end() || it->second.kind == AccelerationStructureKind::OpacityMicromapArray)
	{
		throw std::runtime_error("GetAccelerationStructureResource: handle does not refer to a BLAS or TLAS.");
	}
	AccelerationStructureEntry &entry = it->second;
	if (TopLevelResource(entry) != nullptr)
	{
		return GetAccelerationStructureSRV(handle);
	}

	if (entry.srvResourceHandle == InvalidResourceHandle)
	{
		// No descriptor: a BLAS is only ever reached through a TLAS.
		entry.srvResourceHandle = nextResourceHandle_++;
		ResourceEntry &resourceEntry = resources_[entry.srvResourceHandle];
		resourceEntry.isBuffer = true;
		resourceEntry.currentLayout = ResourceLayout::Undefined;
		resourceEntry.currentSync = ResourceSync::None;
		resourceEntry.currentAccess = ResourceAccess::NoAccess;
	}
	resources_[entry.srvResourceHandle].resourcePtr = entry.blas->GetResource();
	return entry.srvResourceHandle;
}

void D3D12RenderContext::UAVBarrierForAccelerationStructures()
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->EmitUAVBarrier();
}

D3D12Resource *D3D12RenderContext::TopLevelResource(const AccelerationStructureEntry &entry)
{
	switch (entry.kind)
	{
		case AccelerationStructureKind::TLAS: return entry.tlas->GetResource();
		case AccelerationStructureKind::PartitionedTLAS: return entry.partitionedTlas->GetResource();
		default: return nullptr;
	}
}

D3D12_GPU_VIRTUAL_ADDRESS D3D12RenderContext::TopLevelAddress(const AccelerationStructureEntry &entry)
{
	switch (entry.kind)
	{
		case AccelerationStructureKind::TLAS: return entry.tlas->GetGPUVirtualAddress();
		case AccelerationStructureKind::PartitionedTLAS: return entry.partitionedTlas->GetGPUVirtualAddress();
		default: return 0;
	}
}

bool D3D12RenderContext::SupportsPartitionedTLAS() const
{
	if (partitionedTlasSupport_ < 0)
	{
		// The device may report it while its command lists (Streamline's proxies, say) do not pass the interface on.
		bool supported = device_->SupportsPartitionedTLAS();
		if (perFrameResources_.empty())
		{
			return supported; // asked again once the command lists exist
		}
		if (supported && !perFrameResources_[0].graphicsCommandList->SupportsRTASOperations())
		{
			logw("Partitioned TLAS: the device supports it, but its command lists have no "
				 "ID3D12CommandListRaytracing2; using ordinary TLASes");
			supported = false;
		}
		partitionedTlasSupport_ = supported ? 1 : 0;
	}
	return partitionedTlasSupport_ != 0;
}

D3D12_GPU_VIRTUAL_ADDRESS D3D12RenderContext::PartitionedTLASScratch(uint64_t bytes)
{
	if (bytes > partitionedTlasScratchBytes_)
	{
		// Builds of frames still in flight may use the old one.
		if (partitionedTlasScratch_ != nullptr)
		{
			perFrameResources_[currentFrameIndex_].retired.push_back(std::move(partitionedTlasScratch_));
		}
		partitionedTlasScratchBytes_ = AlignUp(bytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
		partitionedTlasScratch_ = device_->CreateAccelerationStructureBuffer(partitionedTlasScratchBytes_, true);
		partitionedTlasScratch_->SetName(L"PartitionedTLASScratch");
	}
	return partitionedTlasScratch_->GetResource()->GetGPUVirtualAddress();
}

void D3D12RenderContext::PartitionedTLASScratchBarrier(D3D12CommandList *cmdList)
{
	cmdList->SetGlobalBarrier(D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE,
							  D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
							  D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE,
							  D3D12_BARRIER_ACCESS_UNORDERED_ACCESS);
}

void D3D12RenderContext::EncodePartitionedTLASWrites(std::span<const PartitionedTLASInstance> instances,
													 std::span<std::byte> out) const
{
	static_assert(sizeof(D3D12_RTAS_PARTITIONED_TLAS_OPERATION_WRITE_INSTANCE_ARGS) == PartitionedTLASWriteStride);
	static_assert(offsetof(D3D12_RTAS_PARTITIONED_TLAS_OPERATION_WRITE_INSTANCE_ARGS, Transform) == 0);
	// The TLAS instance flags it takes keep their values.
	static_assert(static_cast<uint32_t>(D3D12_RTAS_PARTITIONED_TLAS_INSTANCE_FLAG_FORCE_OMM_2_STATE) ==
				  TLASInstanceFlagForceOpacityMicromap2State);
	static_assert(PartitionedTLASGlobalPartition ==
				  static_cast<uint32_t>(D3D12_RTAS_PARTITIONED_TLAS_PARTITION_INDEX_GLOBAL_PARTITION));
	if (out.size() < instances.size() * PartitionedTLASWriteStride)
	{
		throw std::runtime_error("EncodePartitionedTLASWrites: the output is too small.");
	}
	for (size_t i = 0; i < instances.size(); ++i)
	{
		const PartitionedTLASInstance &instance = instances[i];
		D3D12_GPU_VIRTUAL_ADDRESS blasAddress = instance.blasAddress;
		if (blasAddress == 0)
		{
			auto blasIt = accelerationStructures_.find(instance.blas);
			if (blasIt == accelerationStructures_.end() || blasIt->second.kind != AccelerationStructureKind::BLAS)
			{
				throw std::runtime_error("EncodePartitionedTLASWrites: invalid BLAS handle.");
			}
			blasAddress = blasIt->second.blas->GetGPUVirtualAddress();
		}
		D3D12_RTAS_PARTITIONED_TLAS_OPERATION_WRITE_INSTANCE_ARGS args = {};
		std::memcpy(args.Transform, instance.transform, sizeof(args.Transform));
		args.InstanceID = instance.instanceID;
		args.InstanceMask = instance.instanceMask;
		args.InstanceContributionToHitGroupIndex = instance.hitGroupIndex;
		args.InstanceFlags = instance.flags;
		if (instance.explicitBounds)
		{
			args.InstanceFlags |= D3D12_RTAS_PARTITIONED_TLAS_INSTANCE_FLAG_ENABLE_EXPLICIT_AABB;
			args.ExplicitAABB.MinX = instance.boundsMin[0];
			args.ExplicitAABB.MinY = instance.boundsMin[1];
			args.ExplicitAABB.MinZ = instance.boundsMin[2];
			args.ExplicitAABB.MaxX = instance.boundsMax[0];
			args.ExplicitAABB.MaxY = instance.boundsMax[1];
			args.ExplicitAABB.MaxZ = instance.boundsMax[2];
		}
		args.AccelerationStructure = blasAddress;
		args.InstanceIndex = instance.instanceIndex;
		args.PartitionIndex = instance.partition;
		std::memcpy(out.data() + i * PartitionedTLASWriteStride, &args, sizeof(args));
	}
}

std::vector<AccelerationStructureHandle> D3D12RenderContext::CreatePartitionedTLASes(
		const PartitionedTLASDesc &desc, std::span<const PartitionedTLASInstance> instances, uint32_t count)
{
	if (!SupportsPartitionedTLAS())
	{
		throw std::runtime_error("CreatePartitionedTLASes: the device has no partitioned TLAS.");
	}
	if (instances.size() > desc.instanceCount || desc.partitionCount == 0 || count == 0)
	{
		throw std::runtime_error("CreatePartitionedTLASes: more instances than slots, no partitions or none to make.");
	}

	D3D12_RTAS_PARTITIONED_TLAS_INPUTS_DESC inputs = {};
	inputs.Flags = desc.preferFastBuild ? D3D12_RTAS_PARTITIONED_TLAS_FLAG_FAST_BUILD
										: D3D12_RTAS_PARTITIONED_TLAS_FLAG_FAST_TRACE;
	inputs.InstanceCount = desc.instanceCount;
	inputs.MaxInstancePerPartitionCount = desc.maxInstancesPerPartition;
	inputs.PartitionCount = desc.partitionCount;
	inputs.MaxInstanceInGlobalPartitionCount = desc.maxInstancesInGlobalPartition;

	// Every PTLAS of the set is as large as the inputs say, whatever is written to it. Refused here, before anything
	// is made, if the set and its first writes would not fit in the video memory still free, as the driver may remove
	// the device rather than fail an allocation it cannot back.
	const D3D12_RTAS_OPERATION_PREBUILD_INFO prebuild = D3D12PartitionedTLAS::Prebuild(device_.get(), inputs);
	const uint64_t writeBytesNeeded = static_cast<uint64_t>(instances.size()) * PartitionedTLASWriteStride;
	const uint64_t needed = prebuild.ResultDataMaxSizeInBytes * count + prebuild.ScratchDataSizeInBytes;
	constexpr double kMiB = 1024.0 * 1024.0;
	logi("Partitioned TLAS: {} instance(s), {} partition(s) of up to {}, up to {} global: {:.1f} MB each (x{}), "
		 "{:.1f} MB of scratch, {:.1f} MB of first writes",
		 inputs.InstanceCount,
		 inputs.PartitionCount,
		 inputs.MaxInstancePerPartitionCount,
		 inputs.MaxInstanceInGlobalPartitionCount,
		 prebuild.ResultDataMaxSizeInBytes / kMiB,
		 count,
		 prebuild.ScratchDataSizeInBytes / kMiB,
		 writeBytesNeeded / kMiB);
	uint64_t budget = 0;
	uint64_t usage = 0;
	if (device_->QueryLocalVideoMemory(budget, usage))
	{
		const uint64_t free = budget > usage ? budget - usage : 0;
		if (needed > free / 4 * 3)
		{
			throw std::runtime_error(std::format("partitioned TLASes need {:.0f} MB, and only {:.0f} MB of the {:.0f} MB "
												 "video memory budget is free",
												 needed / kMiB,
												 free / kMiB,
												 budget / kMiB));
		}
	}

	// Made before anything is recorded, so a refusal leaves nothing behind.
	std::vector<std::unique_ptr<D3D12PartitionedTLAS>> made;
	for (uint32_t i = 0; i < count; ++i)
	{
		made.push_back(std::make_unique<D3D12PartitionedTLAS>(device_.get(), inputs, framesInFlight_));
	}

	// One upload of the writes, which every first build reads, kept until this frame's commands are done.
	const uint64_t writeBytes = static_cast<uint64_t>(instances.size()) * PartitionedTLASWriteStride;
	D3D12_RESOURCE_DESC1 uploadDesc = {};
	uploadDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	uploadDesc.Width = std::max<uint64_t>(writeBytes, PartitionedTLASWriteStride);
	uploadDesc.Height = 1;
	uploadDesc.DepthOrArraySize = 1;
	uploadDesc.MipLevels = 1;
	uploadDesc.Format = DXGI_FORMAT_UNKNOWN;
	uploadDesc.SampleDesc = { 1, 0 };
	uploadDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	std::unique_ptr<D3D12Buffer> upload =
			device_->CreateBuffer(uploadDesc, D3D12_HEAP_TYPE_UPLOAD, D3D12_BARRIER_LAYOUT_UNDEFINED);
	upload->SetName(L"PartitionedTLASFirstWrites");
	upload->Map();
	EncodePartitionedTLASWrites(instances,
								std::span<std::byte>(static_cast<std::byte *>(upload->GetMappedData()), writeBytes));
	upload->Unmap(0, { 0, static_cast<SIZE_T>(writeBytes) });

	const D3D12_GPU_VIRTUAL_ADDRESS scratch = PartitionedTLASScratch(made.front()->GetScratchSize());
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	D3D12CommandList *cmdList = RecordingList(frameResources);
	std::vector<AccelerationStructureHandle> handles;
	for (std::unique_ptr<D3D12PartitionedTLAS> &ptlas: made)
	{
		PartitionedTLASScratchBarrier(cmdList);
		ptlas->WriteInstances(cmdList,
							  currentFrame_,
							  upload->GetResource()->GetGPUVirtualAddress(),
							  static_cast<uint32_t>(instances.size()),
							  scratch,
							  true);
		AccelerationStructureEntry entry;
		entry.kind = AccelerationStructureKind::PartitionedTLAS;
		entry.partitionedTlas = std::move(ptlas);
		const AccelerationStructureHandle handle = nextAccelerationStructureHandle_++;
		accelerationStructures_[handle] = std::move(entry);
		handles.push_back(handle);
	}
	frameResources.retired.push_back(std::move(upload));
	return handles;
}

void D3D12RenderContext::UpdatePartitionedTLAS(AccelerationStructureHandle handle,
											   ResourceHandle writes,
											   uint64_t offset,
											   uint32_t writeCount)
{
	auto it = accelerationStructures_.find(handle);
	if (it == accelerationStructures_.end() || it->second.kind != AccelerationStructureKind::PartitionedTLAS)
	{
		throw std::runtime_error("UpdatePartitionedTLAS: handle does not refer to a partitioned TLAS.");
	}
	auto writesIt = resources_.find(writes);
	if (writesIt == resources_.end() || !writesIt->second.isBuffer || (offset % 8) != 0)
	{
		throw std::runtime_error("UpdatePartitionedTLAS: the writes must be a buffer, at a multiple of 8 bytes.");
	}
	if (writeCount == 0)
	{
		return;
	}
	D3D12PartitionedTLAS &ptlas = *it->second.partitionedTlas;
	const D3D12_GPU_VIRTUAL_ADDRESS scratch = PartitionedTLASScratch(ptlas.GetScratchSize());
	D3D12CommandList *cmdList = RecordingList(perFrameResources_[currentFrameIndex_]);
	PartitionedTLASScratchBarrier(cmdList);
	ptlas.WriteInstances(cmdList,
						 currentFrame_,
						 writesIt->second.resourcePtr->GetResource()->GetGPUVirtualAddress() + offset,
						 writeCount,
						 scratch,
						 false);
}

bool D3D12RenderContext::SupportsClusterAccelerationStructures() const
{
	return SupportsPartitionedTLAS() && device_->SupportsClusteredGeometry();
}

D3D12_GPU_VIRTUAL_ADDRESS D3D12RenderContext::ResolveBufferAddress(const BufferAddress &address, const char *what) const
{
	if (address.buffer == InvalidResourceHandle)
	{
		return 0;
	}
	auto it = resources_.find(address.buffer);
	if (it == resources_.end() || !it->second.isBuffer)
	{
		throw std::runtime_error(std::format("Cluster operation: the {} is not a buffer.", what));
	}
	return it->second.resourcePtr->GetResource()->GetGPUVirtualAddress() + address.offset;
}

uint64_t D3D12RenderContext::GetBufferGPUAddress(ResourceHandle buffer) const
{
	BufferAddress address;
	address.buffer = buffer;
	return ResolveBufferAddress(address, "buffer");
}

namespace
{
	D3D12_RTAS_OPERATION_MODE ToNativeClusterMode(ClusterOperationMode mode)
	{
		return mode == ClusterOperationMode::ExplicitDestinations ? D3D12_RTAS_OPERATION_MODE_EXPLICIT_DESTINATIONS
																   : D3D12_RTAS_OPERATION_MODE_IMPLICIT_DESTINATIONS;
	}

	D3D12_RTAS_CLUSTER_TRIANGLES_INPUTS_DESC ToNativeClusterTriangles(const ClusterTrianglesLimits &limits,
																	  ClusterOperationMode mode)
	{
		D3D12_RTAS_CLUSTER_TRIANGLES_INPUTS_DESC desc = {};
		desc.ClusterLimits.MaxArgCount = limits.maxArgCount;
		desc.ClusterLimits.MaxGeometryIndexValue = limits.maxGeometryIndex;
		desc.ClusterLimits.MaxUniqueGeometryIndexAndFlagsCountPerCluster = 1;
		desc.ClusterLimits.MaxTriangleCountPerCluster = limits.maxTrianglesPerCluster;
		desc.ClusterLimits.MaxUniqueVertexIndexCountPerCluster = limits.maxVerticesPerCluster;
		desc.ClusterLimits.MaxTotalTriangleCount = limits.maxTotalTriangles;
		desc.ClusterLimits.MaxSumOfUniqueVertexIndexCounts = limits.maxTotalVertices;
		desc.ClusterLimits.MaxOpacityMicromapIndicesPerCluster = 0;
		desc.Flags = D3D12_RTAS_OPERATION_FLAG_FAST_TRACE;
		desc.Mode = ToNativeClusterMode(mode);
		desc.VertexFormat = D3D12_VERTEX_FORMAT_FLOAT32_3;
		desc.IndexFormat = D3D12_INDEX_FORMAT_UINT32;
		desc.GeometryIndexAndFlagsIndexFormat = D3D12_INDEX_FORMAT_NONE;
		desc.OpacityMicromapIndexFormat = D3D12_INDEX_FORMAT_NONE;
		desc.MinPositionTruncateBitCount = 0;
		return desc;
	}

	D3D12_RTAS_CLAS_INPUTS_DESC ToNativeClusterBLAS(const ClusterBLASLimits &limits, ClusterOperationMode mode)
	{
		D3D12_RTAS_CLAS_INPUTS_DESC desc = {};
		desc.Flags = D3D12_RTAS_OPERATION_FLAG_FAST_TRACE;
		desc.MaxArgCount = limits.maxArgCount;
		desc.Mode = ToNativeClusterMode(mode);
		desc.MaxTotalClasCount = limits.maxTotalClusters;
		desc.MaxClasCountPerArg = limits.maxClustersPerArg;
		return desc;
	}
} // namespace

ClusterOperationSizes D3D12RenderContext::GetClusterTrianglesSizes(const ClusterTrianglesLimits &limits,
																	ClusterOperationMode mode)
{
	const D3D12_RTAS_CLUSTER_TRIANGLES_INPUTS_DESC desc = ToNativeClusterTriangles(limits, mode);
	D3D12_RTAS_OPERATION_INPUTS inputs = {};
	inputs.Type = D3D12_RTAS_OPERATION_TYPE_BUILD_CLAS_FROM_TRIANGLES;
	inputs.pClusterTrianglesDesc = &desc;
	D3D12_RTAS_OPERATION_PREBUILD_INFO info = {};
	device_->GetRTASOperationPrebuildInfo(inputs, info);
	return { info.ResultDataMaxSizeInBytes, info.ScratchDataSizeInBytes };
}

ClusterOperationSizes D3D12RenderContext::GetClusterBLASSizes(const ClusterBLASLimits &limits, ClusterOperationMode mode)
{
	const D3D12_RTAS_CLAS_INPUTS_DESC desc = ToNativeClusterBLAS(limits, mode);
	D3D12_RTAS_OPERATION_INPUTS inputs = {};
	inputs.Type = D3D12_RTAS_OPERATION_TYPE_BUILD_BLAS_FROM_CLAS;
	inputs.pClasDesc = &desc;
	D3D12_RTAS_OPERATION_PREBUILD_INFO info = {};
	device_->GetRTASOperationPrebuildInfo(inputs, info);
	return { info.ResultDataMaxSizeInBytes, info.ScratchDataSizeInBytes };
}

void D3D12RenderContext::ExecuteClusterOperation(const D3D12_RTAS_OPERATION_INPUTS &inputs,
												 const ClusterOperationBatch &batch)
{
	D3D12_RTAS_BATCHED_OPERATION_DATA data = {};
	data.AddressResolutionFlags = D3D12_RTAS_OPERATION_ADDRESS_RESOLUTION_FLAG_NONE;
	data.BatchResultData = ResolveBufferAddress(batch.resultData, "result data");
	data.BatchScratchData = ResolveBufferAddress(batch.scratch, "scratch");
	data.ResultAddressArray.StartAddress = ResolveBufferAddress(batch.resultAddresses, "result address array");
	data.ResultAddressArray.StrideInBytes = batch.resultAddresses.stride != 0 ? batch.resultAddresses.stride : 8;
	data.IndirectArgumentArray.StartAddress = ResolveBufferAddress(batch.args, "argument array");
	data.IndirectArgumentArray.StrideInBytes = batch.args.stride;
	data.IndirectArgumentArraySize = ResolveBufferAddress(batch.argCount, "argument count");
	if (data.IndirectArgumentArray.StartAddress == 0 || data.ResultAddressArray.StartAddress == 0 ||
		(data.BatchScratchData % D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT) != 0)
	{
		throw std::runtime_error("Cluster operation: no arguments, no result addresses or unaligned scratch.");
	}

	D3D12_RTAS_OPERATION_DESC desc = {};
	desc.Inputs = inputs;
	desc.pBatchedOperationData = &data;
	D3D12CommandList *cmdList = RecordingList(perFrameResources_[currentFrameIndex_]);
	cmdList->ExecuteIndirectRTASOperations(std::span<const D3D12_RTAS_OPERATION_DESC>(&desc, 1));
}

void D3D12RenderContext::BuildClustersFromTriangles(const ClusterTrianglesLimits &limits,
													ClusterOperationMode mode,
													const ClusterOperationBatch &batch)
{
	static_assert(sizeof(D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS) == ClusterTrianglesArgsSize);
	if (limits.maxArgCount == 0)
	{
		return;
	}
	const D3D12_RTAS_CLUSTER_TRIANGLES_INPUTS_DESC desc = ToNativeClusterTriangles(limits, mode);
	D3D12_RTAS_OPERATION_INPUTS inputs = {};
	inputs.Type = D3D12_RTAS_OPERATION_TYPE_BUILD_CLAS_FROM_TRIANGLES;
	inputs.pClusterTrianglesDesc = &desc;
	ExecuteClusterOperation(inputs, batch);
}

void D3D12RenderContext::BuildClusterBLASes(const ClusterBLASLimits &limits,
											ClusterOperationMode mode,
											const ClusterOperationBatch &batch)
{
	static_assert(sizeof(D3D12_RTAS_OPERATION_BUILD_BLAS_FROM_CLAS_ARGS) == ClusterBLASArgsSize);
	if (limits.maxArgCount == 0)
	{
		return;
	}
	const D3D12_RTAS_CLAS_INPUTS_DESC desc = ToNativeClusterBLAS(limits, mode);
	D3D12_RTAS_OPERATION_INPUTS inputs = {};
	inputs.Type = D3D12_RTAS_OPERATION_TYPE_BUILD_BLAS_FROM_CLAS;
	inputs.pClasDesc = &desc;
	ExecuteClusterOperation(inputs, batch);
}

void D3D12RenderContext::UpdatePartitionedTLASFromGPU(AccelerationStructureHandle handle,
													  const BufferAddress &opCount,
													  const BufferAddress &ops)
{
	static_assert(sizeof(D3D12_RTAS_PARTITIONED_TLAS_OPERATION) == 24);
	auto it = accelerationStructures_.find(handle);
	if (it == accelerationStructures_.end() || it->second.kind != AccelerationStructureKind::PartitionedTLAS)
	{
		throw std::runtime_error("UpdatePartitionedTLASFromGPU: handle does not refer to a partitioned TLAS.");
	}
	const D3D12_GPU_VIRTUAL_ADDRESS countAddress = ResolveBufferAddress(opCount, "operation count");
	const D3D12_GPU_VIRTUAL_ADDRESS opsAddress = ResolveBufferAddress(ops, "operations");
	if (countAddress == 0 || opsAddress == 0 || (countAddress % 4) != 0 || (opsAddress % 8) != 0)
	{
		throw std::runtime_error("UpdatePartitionedTLASFromGPU: the count and operations must be aligned buffers.");
	}
	D3D12PartitionedTLAS &ptlas = *it->second.partitionedTlas;
	const D3D12_GPU_VIRTUAL_ADDRESS scratch = PartitionedTLASScratch(ptlas.GetScratchSize());
	D3D12CommandList *cmdList = RecordingList(perFrameResources_[currentFrameIndex_]);
	PartitionedTLASScratchBarrier(cmdList);
	ptlas.ApplyOperations(cmdList, countAddress, opsAddress, scratch);
}

void D3D12RenderContext::DestroyAccelerationStructure(AccelerationStructureHandle handle)
{
	auto it = accelerationStructures_.find(handle);
	if (it == accelerationStructures_.end())
	{
		return;
	}

	if (it->second.srvResourceHandle != InvalidResourceHandle)
	{
		DestroyResource(it->second.srvResourceHandle);
	}

	accelerationStructures_.erase(it);
}

static D3D12_INDIRECT_ARGUMENT_TYPE TranslateIndirectCommandType(IndirectCommandType type)
{
	switch (type)
	{
		case IndirectCommandType::Dispatch:
			return D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
		case IndirectCommandType::Draw:
			return D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
		case IndirectCommandType::DispatchMesh:
			return D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
	}
	throw std::runtime_error("Invalid IndirectCommandType.");
}

CommandSignatureHandle D3D12RenderContext::CreateCommandSignature(IndirectCommandType type,
																  uint32_t rootConstantsSizeInBytes,
																  PipelineHandle pipeline)
{
	ID3D12RootSignature *rootSignature = nullptr;
	if (rootConstantsSizeInBytes > 0)
	{
		if (auto it = computePipelines_.find(pipeline); it != computePipelines_.end())
		{
			rootSignature = it->second->GetNativeRootSignature().Get();
		}
		else if (auto git = graphicsPipelines_.find(pipeline); git != graphicsPipelines_.end())
		{
			rootSignature = git->second->GetNativeRootSignature().Get();
		}
		else
		{
			throw std::runtime_error("CreateCommandSignature: invalid pipeline handle for root-constants signature.");
		}
	}

	Microsoft::WRL::ComPtr<ID3D12CommandSignature> commandSignature;
	switch (TranslateIndirectCommandType(type))
	{
		case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
			commandSignature = device_->CreateDispatchIndirectCommandSignature(rootSignature, rootConstantsSizeInBytes);
			break;
		case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
			commandSignature = device_->CreateDrawIndirectCommandSignature(rootSignature, rootConstantsSizeInBytes);
			break;
		case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
			commandSignature =
					device_->CreateDispatchMeshIndirectCommandSignature(rootSignature, rootConstantsSizeInBytes);
			break;
		default:
			throw std::runtime_error("Invalid IndirectCommandType.");
	}

	const CommandSignatureHandle handle = nextCommandSignatureHandle_++;
	commandSignatures_[handle] = std::move(commandSignature);
	return handle;
}

void D3D12RenderContext::ExecuteIndirect(CommandSignatureHandle signature,
										 ResourceHandle argumentBuffer,
										 uint64_t argumentBufferOffset,
										 uint32_t maxCommandCount,
										 ResourceHandle countBuffer,
										 uint64_t countBufferOffset)
{
	ValidateRootParameters("ExecuteIndirect");

	auto signatureIt = commandSignatures_.find(signature);
	if (signatureIt == commandSignatures_.end())
	{
		throw std::runtime_error("Invalid command signature handle.");
	}

	auto argumentIt = resources_.find(argumentBuffer);
	if (argumentIt == resources_.end())
	{
		throw std::runtime_error("ExecuteIndirect: invalid argument buffer handle.");
	}

	ID3D12Resource *countResource = nullptr;
	if (countBuffer != InvalidResourceHandle)
	{
		auto countIt = resources_.find(countBuffer);
		if (countIt == resources_.end())
		{
			throw std::runtime_error("ExecuteIndirect: invalid count buffer handle.");
		}
		countResource = countIt->second.resourcePtr->GetResource();
	}

	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->ExecuteIndirect(signatureIt->second.Get(),
														maxCommandCount,
														argumentIt->second.resourcePtr->GetResource(),
														static_cast<UINT>(argumentBufferOffset),
														countResource,
														static_cast<UINT>(countBufferOffset));
}

static D3D12_RESOURCE_DIMENSION TranslateDimension(TextureDimension dimension)
{
	switch (dimension)
	{
		case TextureDimension::Texture1D:
			return D3D12_RESOURCE_DIMENSION_TEXTURE1D;
		case TextureDimension::Texture3D:
			return D3D12_RESOURCE_DIMENSION_TEXTURE3D;
		case TextureDimension::Texture2D:
		case TextureDimension::TextureCube:
		default:
			return D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	}
}

static bool HoldsAccelerationStructure(const BufferDesc &desc)
{
	return (static_cast<uint32_t>(desc.usageFlags) & static_cast<uint32_t>(ResourceUsageFlags::AccelerationStructure)) != 0;
}

static D3D12_RESOURCE_FLAGS TranslateUsageFlags(ResourceUsageFlags usageFlags)
{
	D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
	const uint32_t bits = static_cast<uint32_t>(usageFlags);

	if (bits & static_cast<uint32_t>(ResourceUsageFlags::RenderTarget))
		flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	if (bits & static_cast<uint32_t>(ResourceUsageFlags::DepthStencil))
		flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	if (bits & static_cast<uint32_t>(ResourceUsageFlags::UnorderedAccess))
		flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	if (bits & static_cast<uint32_t>(ResourceUsageFlags::AccelerationStructure))
		flags |= D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

	return flags;
}

DescriptorHandle D3D12RenderContext::CreateTextureViewDescriptor(D3D12Resource *resource, const TextureViewDesc &desc)
{
	const D3D12_RESOURCE_DESC resourceDesc = resource->GetResource()->GetDesc();
	const DXGI_FORMAT format =
			desc.format == Format::Unknown ? resourceDesc.Format : static_cast<DXGI_FORMAT>(desc.format);

	const bool isCube = desc.dimension == TextureDimension::TextureCube;
	const bool is3D = desc.dimension == TextureDimension::Texture3D;
	const bool is1D = desc.dimension == TextureDimension::Texture1D;

	const uint32_t mipLevels = resourceDesc.MipLevels;
	if (desc.baseMip >= mipLevels)
	{
		throw std::runtime_error("CreateTextureView: baseMip is out of range.");
	}
	const uint32_t remainingMips = mipLevels - desc.baseMip;
	const uint32_t mipCount = desc.mipCount == 0 ? remainingMips : desc.mipCount;

	// Slices of a 3D texture are depth slices; for everything else they are array slices.
	const uint32_t totalSlices = resourceDesc.DepthOrArraySize;
	if (desc.firstSlice >= totalSlices)
	{
		throw std::runtime_error("CreateTextureView: firstSlice is out of range.");
	}
	const uint32_t sliceCount = desc.sliceCount == 0 ? totalSlices - desc.firstSlice : desc.sliceCount;
	if (mipCount > remainingMips || desc.firstSlice + sliceCount > totalSlices)
	{
		throw std::runtime_error("CreateTextureView: mip or slice range exceeds the resource.");
	}

	switch (desc.viewType)
	{
		case ResourceViewType::ShaderResource:
		{
			D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
			srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			// A typeless resource (e.g. a depth-stencil texture also sampled as a colour
			// texture) has no valid SRV format of its own; view it through its typed
			// equivalent instead.
			srvDesc.Format = format == DXGI_FORMAT_R32_TYPELESS ? DXGI_FORMAT_R32_FLOAT : format;
			if (isCube)
			{
				srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
				srvDesc.TextureCube.MostDetailedMip = desc.baseMip;
				srvDesc.TextureCube.MipLevels = mipCount;
				if (desc.firstSlice != 0)
				{
					// A cube SRV over a later face group needs the array form.
					if (desc.firstSlice % kCubeFaceCount != 0)
					{
						throw std::runtime_error("CreateTextureView: cube firstSlice must be a multiple of 6.");
					}
					srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
					srvDesc.TextureCubeArray.MostDetailedMip = desc.baseMip;
					srvDesc.TextureCubeArray.MipLevels = mipCount;
					srvDesc.TextureCubeArray.First2DArrayFace = desc.firstSlice;
					srvDesc.TextureCubeArray.NumCubes = 1;
				}
			}
			else if (is3D)
			{
				srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
				srvDesc.Texture3D.MostDetailedMip = desc.baseMip;
				srvDesc.Texture3D.MipLevels = mipCount;
			}
			else if (is1D)
			{
				if (desc.asArray)
				{
					srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
					srvDesc.Texture1DArray.MostDetailedMip = desc.baseMip;
					srvDesc.Texture1DArray.MipLevels = mipCount;
					srvDesc.Texture1DArray.FirstArraySlice = desc.firstSlice;
					srvDesc.Texture1DArray.ArraySize = sliceCount;
				}
				else
				{
					srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
					srvDesc.Texture1D.MostDetailedMip = desc.baseMip;
					srvDesc.Texture1D.MipLevels = mipCount;
				}
			}
			else if (desc.asArray)
			{
				srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
				srvDesc.Texture2DArray.MostDetailedMip = desc.baseMip;
				srvDesc.Texture2DArray.MipLevels = mipCount;
				srvDesc.Texture2DArray.FirstArraySlice = desc.firstSlice;
				srvDesc.Texture2DArray.ArraySize = sliceCount;
			}
			else
			{
				srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				srvDesc.Texture2D.MostDetailedMip = desc.baseMip;
				srvDesc.Texture2D.MipLevels = mipCount;
			}
			return resourceDescriptorHeap_->CreateSRV(resource, srvDesc);
		}
		case ResourceViewType::UnorderedAccess:
		{
			D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
			uavDesc.Format = format;
			if (isCube || (!is3D && !is1D && desc.asArray))
			{
				// A cube has no UAV dimension of its own; its faces are written as an array.
				uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
				uavDesc.Texture2DArray.MipSlice = desc.baseMip;
				uavDesc.Texture2DArray.FirstArraySlice = desc.firstSlice;
				uavDesc.Texture2DArray.ArraySize = sliceCount;
			}
			else if (is3D)
			{
				uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
				uavDesc.Texture3D.MipSlice = desc.baseMip;
				uavDesc.Texture3D.FirstWSlice = desc.firstSlice;
				uavDesc.Texture3D.WSize = sliceCount;
			}
			else if (is1D)
			{
				if (desc.asArray)
				{
					uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
					uavDesc.Texture1DArray.MipSlice = desc.baseMip;
					uavDesc.Texture1DArray.FirstArraySlice = desc.firstSlice;
					uavDesc.Texture1DArray.ArraySize = sliceCount;
				}
				else
				{
					uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
					uavDesc.Texture1D.MipSlice = desc.baseMip;
				}
			}
			else
			{
				uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
				uavDesc.Texture2D.MipSlice = desc.baseMip;
			}
			return resourceDescriptorHeap_->CreateUAV(resource, uavDesc);
		}
		case ResourceViewType::ConstantBuffer:
			throw std::runtime_error("CreateTextureView: ConstantBuffer views are not supported for textures.");
	}

	throw std::runtime_error("Invalid ResourceViewType.");
}

DescriptorHandle D3D12RenderContext::CreateBufferViewDescriptor(D3D12Resource *resource,
																ResourceViewType viewType,
																uint64_t sizeInBytes,
																uint32_t structureByteStride,
																bool accelerationStructure)
{
	if (accelerationStructure)
	{
		// Only builds write an acceleration structure, so its one view is the SRV that traces it.
		if (viewType != ResourceViewType::ShaderResource)
		{
			throw std::runtime_error("An acceleration structure buffer only has a shader resource view.");
		}
		return resourceDescriptorHeap_->CreateAccelerationStructureSRV(resource->GetResource()->GetGPUVirtualAddress());
	}

	switch (viewType)
	{
		case ResourceViewType::ShaderResource:
		{
			D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
			srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srvDesc.Format = DXGI_FORMAT_UNKNOWN;
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			const uint32_t stride = structureByteStride != 0 ? structureByteStride : 4;
			srvDesc.Buffer.NumElements = static_cast<UINT>(sizeInBytes / stride);
			srvDesc.Buffer.StructureByteStride = structureByteStride;
			return resourceDescriptorHeap_->CreateSRV(resource, srvDesc);
		}
		case ResourceViewType::UnorderedAccess:
		{
			D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
			uavDesc.Format = DXGI_FORMAT_UNKNOWN;
			uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			const uint32_t stride = structureByteStride != 0 ? structureByteStride : 4;
			uavDesc.Buffer.NumElements = static_cast<UINT>(sizeInBytes / stride);
			uavDesc.Buffer.StructureByteStride = structureByteStride;
			return resourceDescriptorHeap_->CreateUAV(resource, uavDesc);
		}
		case ResourceViewType::ConstantBuffer:
		{
			D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc = {};
			cbvDesc.BufferLocation = resource->GetResource()->GetGPUVirtualAddress();
			cbvDesc.SizeInBytes = static_cast<UINT>((sizeInBytes + 255) & ~255ull);
			return resourceDescriptorHeap_->CreateCBV(cbvDesc);
		}
	}

	throw std::runtime_error("Invalid ResourceViewType.");
}

static D3D12_RESOURCE_DESC1 MakeTextureResourceDesc(const TextureDesc &desc)
{
	const bool isCube = desc.dimension == TextureDimension::TextureCube;

	D3D12_RESOURCE_DESC1 resourceDesc = {};
	resourceDesc.Dimension = TranslateDimension(desc.dimension);
	resourceDesc.Width = desc.width;
	resourceDesc.Height = desc.height;
	resourceDesc.DepthOrArraySize =
			isCube ? static_cast<UINT16>(kCubeFaceCount) : static_cast<UINT16>(desc.depthOrArraySize);
	resourceDesc.MipLevels = static_cast<UINT16>(desc.mipLevels);
	resourceDesc.Format = static_cast<DXGI_FORMAT>(desc.format);
	resourceDesc.SampleDesc = { 1, 0 };
	resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	resourceDesc.Flags = TranslateUsageFlags(desc.usageFlags);
	return resourceDesc;
}

// Null unless the texture is a render target or depth stencil.
static const D3D12_CLEAR_VALUE *MakeClearValue(const TextureDesc &desc,
											   const D3D12_RESOURCE_DESC1 &resourceDesc,
											   D3D12_CLEAR_VALUE &storage)
{
	storage = {};
	if (resourceDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
	{
		switch (resourceDesc.Format)
		{
		case DXGI_FORMAT_R32_TYPELESS: storage.Format = DXGI_FORMAT_D32_FLOAT; break;
		case DXGI_FORMAT_R24G8_TYPELESS: storage.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; break;
		default: storage.Format = resourceDesc.Format; break;
		}
		storage.DepthStencil.Depth = desc.clearValue.depth;
		return &storage;
	}
	if (resourceDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
	{
		storage.Format = resourceDesc.Format;
		std::memcpy(storage.Color, desc.clearValue.colour, sizeof(storage.Color));
		return &storage;
	}
	return nullptr;
}

static D3D12_RESOURCE_DESC1 MakeBufferResourceDesc(const BufferDesc &desc)
{
	D3D12_RESOURCE_DESC1 resourceDesc = {};
	resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	resourceDesc.Width = desc.sizeInBytes;
	resourceDesc.Height = 1;
	resourceDesc.DepthOrArraySize = 1;
	resourceDesc.MipLevels = 1;
	resourceDesc.Format = DXGI_FORMAT_UNKNOWN;
	resourceDesc.SampleDesc = { 1, 0 };
	resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	resourceDesc.Flags = TranslateUsageFlags(desc.usageFlags);
	return resourceDesc;
}

// Touches only the device, so any thread may call it.
std::unique_ptr<D3D12Texture> D3D12RenderContext::MakeTexture(const TextureDesc &desc)
{
	const D3D12_RESOURCE_DESC1 resourceDesc = MakeTextureResourceDesc(desc);
	D3D12_CLEAR_VALUE clearValue;

	std::unique_ptr<D3D12Texture> texture =
			device_->CreateTexture(resourceDesc,
								   D3D12_HEAP_TYPE_DEFAULT,
								   static_cast<D3D12_BARRIER_LAYOUT>(desc.initialLayout),
								   MakeClearValue(desc, resourceDesc, clearValue));
	if (!desc.debugName.empty())
	{
		texture->SetName(desc.debugName);
	}
	return texture;
}

ResourceHandle D3D12RenderContext::CreateTextureResourceAndView(const TextureDesc &desc,
																ResourceViewType viewType,
																D3D12Texture **outTexture)
{
	std::unique_ptr<D3D12Texture> texture = MakeTexture(desc);
	*outTexture = texture.get();
	return RegisterTexture(std::move(texture), desc, viewType);
}

ResourceHandle D3D12RenderContext::RegisterTexture(std::unique_ptr<D3D12Texture> texture,
												   const TextureDesc &desc,
												   ResourceViewType viewType)
{
	TextureViewDesc viewDesc;
	viewDesc.format = desc.format;
	viewDesc.viewType = viewType;
	viewDesc.dimension = desc.dimension;
	const DescriptorHandle descriptorIndex = CreateTextureViewDescriptor(texture.get(), viewDesc);

	const ResourceHandle handle = nextResourceHandle_++;
	ResourceEntry &entry = resources_[handle];
	entry.resourcePtr = texture.get();
	entry.ownedResource = std::move(texture);
	entry.isBuffer = false;
	entry.descriptorIndex = descriptorIndex;
	entry.currentLayout = ResourceLayout::Undefined;
	entry.currentSync = ResourceSync::None;
	entry.currentAccess = ResourceAccess::NoAccess;

	return handle;
}

ResourceHandle D3D12RenderContext::CreateBufferResourceAndView(const BufferDesc &desc,
															   ResourceViewType viewType,
															   D3D12Buffer **outBuffer)
{
	const D3D12_RESOURCE_DESC1 resourceDesc = MakeBufferResourceDesc(desc);

	std::unique_ptr<D3D12Buffer> buffer = device_->CreateBuffer(resourceDesc,
																D3D12_HEAP_TYPE_DEFAULT,
																static_cast<D3D12_BARRIER_LAYOUT>(desc.initialLayout));
	if (!desc.debugName.empty())
	{
		buffer->SetName(desc.debugName);
	}

	const DescriptorHandle descriptorIndex = CreateBufferViewDescriptor(
			buffer.get(), viewType, desc.sizeInBytes, desc.structureByteStride, HoldsAccelerationStructure(desc));

	const ResourceHandle handle = nextResourceHandle_++;
	ResourceEntry &entry = resources_[handle];
	entry.resourcePtr = buffer.get();
	*outBuffer = buffer.get();
	entry.ownedResource = std::move(buffer);
	entry.isBuffer = true;
	entry.descriptorIndex = descriptorIndex;
	entry.currentLayout = ResourceLayout::Undefined;
	entry.currentSync = ResourceSync::None;
	entry.currentAccess = ResourceAccess::NoAccess;

	return handle;
}

ResourceHandle D3D12RenderContext::CreateTexture(const TextureDesc &desc, ResourceViewType viewType)
{
	D3D12Texture *texture = nullptr;
	const ResourceHandle handle = CreateTextureResourceAndView(desc, viewType, &texture);
	return handle;
}

ResourceHandle D3D12RenderContext::CreateTextureView(ResourceHandle existingTexture, const TextureViewDesc &desc)
{
	auto it = resources_.find(existingTexture);
	if (it == resources_.end() || it->second.isBuffer)
	{
		throw std::runtime_error("CreateTextureView: invalid or non-texture resource handle.");
	}

	const DescriptorHandle descriptorIndex = CreateTextureViewDescriptor(it->second.resourcePtr, desc);

	const ResourceHandle handle = nextResourceHandle_++;
	ResourceEntry &entry = resources_[handle];
	entry.resourcePtr = it->second.resourcePtr; // non-owning: ownedResource stays null
	entry.isBuffer = false;
	entry.descriptorIndex = descriptorIndex;
	entry.currentLayout = ResourceLayout::Undefined;
	entry.currentSync = ResourceSync::None;
	entry.currentAccess = ResourceAccess::NoAccess;

	return handle;
}

ResourceHandle D3D12RenderContext::CreateBuffer(const BufferDesc &desc, ResourceViewType viewType)
{
	D3D12Buffer *buffer = nullptr;
	const ResourceHandle handle = CreateBufferResourceAndView(desc, viewType, &buffer);
	return handle;
}

std::vector<ResourceHandle> D3D12RenderContext::CreateBufferArray(std::span<const BufferDesc> descs,
																	ResourceViewType viewType)
{
	const uint32_t baseIndex =
			resourceDescriptorHeap_->AllocateContiguousDescriptors(static_cast<uint32_t>(descs.size()));

	std::vector<ResourceHandle> views;
	views.reserve(descs.size());

	for (size_t i = 0; i < descs.size(); ++i)
	{
		const BufferDesc &desc = descs[i];
		const uint32_t descriptorIndex = baseIndex + static_cast<uint32_t>(i);

		D3D12_RESOURCE_DESC1 resourceDesc = {};
		resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		resourceDesc.Width = desc.sizeInBytes;
		resourceDesc.Height = 1;
		resourceDesc.DepthOrArraySize = 1;
		resourceDesc.MipLevels = 1;
		resourceDesc.Format = DXGI_FORMAT_UNKNOWN;
		resourceDesc.SampleDesc = { 1, 0 };
		resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		resourceDesc.Flags = TranslateUsageFlags(desc.usageFlags);

		std::unique_ptr<D3D12Buffer> buffer =
				device_->CreateBuffer(resourceDesc,
									  D3D12_HEAP_TYPE_DEFAULT,
									  static_cast<D3D12_BARRIER_LAYOUT>(desc.initialLayout));
		if (!desc.debugName.empty())
		{
			buffer->SetName(desc.debugName);
		}

		const uint32_t stride = desc.structureByteStride != 0 ? desc.structureByteStride : 4;
		if (viewType == ResourceViewType::UnorderedAccess)
		{
			D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
			uavDesc.Format = DXGI_FORMAT_UNKNOWN;
			uavDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			uavDesc.Buffer.NumElements = static_cast<UINT>(desc.sizeInBytes / stride);
			uavDesc.Buffer.StructureByteStride = desc.structureByteStride;
			resourceDescriptorHeap_->CreateUAVAt(descriptorIndex, buffer.get(), uavDesc);
		}
		else
		{
			D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
			srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srvDesc.Format = DXGI_FORMAT_UNKNOWN;
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srvDesc.Buffer.NumElements = static_cast<UINT>(desc.sizeInBytes / stride);
			srvDesc.Buffer.StructureByteStride = desc.structureByteStride;
			resourceDescriptorHeap_->CreateSRVAt(descriptorIndex, buffer.get(), srvDesc);
		}

		const ResourceHandle handle = nextResourceHandle_++;
		ResourceEntry &entry = resources_[handle];
		entry.resourcePtr = buffer.get();
		entry.ownedResource = std::move(buffer);
		entry.isBuffer = true;
		entry.descriptorIndex = DescriptorHandle{ descriptorIndex };
		entry.currentLayout = ResourceLayout::Undefined;
		entry.currentSync = ResourceSync::None;
		entry.currentAccess = ResourceAccess::NoAccess;

		views.push_back(handle);
	}

	return views;
}

UploadBatchHandle D3D12RenderContext::BeginUpload()
{
	UploadBatchEntry entry;
	entry.cmdList = device_->CreateCommandList(D3D12CommandListType::Copy);
	entry.fence = device_->CreateFence(0);
	entry.cmdList->SetName("UploadBatch_CopyList");
	entry.cmdList->BeginCommandList();

	const UploadBatchHandle handle = nextUploadBatchHandle_++;
	uploadBatches_[handle] = std::move(entry);
	return handle;
}

ResourceHandle D3D12RenderContext::CreateBuffer(const BufferDesc &desc,
												  ResourceViewType viewType,
												  const void *initialData,
												  UploadBatchHandle batch)
{
	D3D12Buffer *buffer = nullptr;
	const ResourceHandle handle = CreateBufferResourceAndView(desc, viewType, &buffer);

	if (initialData)
	{
		auto batchIt = uploadBatches_.find(batch);
		if (batchIt == uploadBatches_.end())
		{
			throw std::runtime_error("CreateBuffer: invalid upload batch handle.");
		}
		UploadBatchEntry &batchEntry = batchIt->second;

		const uint64_t alignedSize = AlignUp(desc.sizeInBytes, 256);
		D3D12_RESOURCE_DESC1 stagingDesc = {};
		stagingDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		stagingDesc.Width = alignedSize;
		stagingDesc.Height = 1;
		stagingDesc.DepthOrArraySize = 1;
		stagingDesc.MipLevels = 1;
		stagingDesc.Format = DXGI_FORMAT_UNKNOWN;
		stagingDesc.SampleDesc = { 1, 0 };
		stagingDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

		std::unique_ptr<D3D12Buffer> staging =
				device_->CreateBuffer(stagingDesc, D3D12_HEAP_TYPE_UPLOAD, D3D12_BARRIER_LAYOUT_UNDEFINED);
		staging->Map();
		std::memcpy(staging->GetMappedData(), initialData, desc.sizeInBytes);
		staging->Unmap();

		batchEntry.cmdList->CopyBufferRegion(buffer, 0, staging.get(), 0, desc.sizeInBytes);
		batchEntry.hasCopyWork = true;
		batchEntry.stagingBuffers.push_back(std::move(staging));
	}

	return handle;
}

ResourceHandle D3D12RenderContext::CreateTexture(const TextureDesc &desc,
												   ResourceViewType viewType,
												   std::span<const TextureMipData> mipData,
												   UploadBatchHandle batch)
{
	D3D12Texture *texture = nullptr;
	const ResourceHandle handle = CreateTextureResourceAndView(desc, viewType, &texture);

	if (!mipData.empty())
	{
		assert(mipData.size() == desc.mipLevels);

		auto batchIt = uploadBatches_.find(batch);
		if (batchIt == uploadBatches_.end())
		{
			throw std::runtime_error("CreateTexture: invalid upload batch handle.");
		}
		UploadBatchEntry &batchEntry = batchIt->second;

		batchEntry.stagingBuffers.push_back(RecordTextureUpload(*batchEntry.cmdList, texture, desc, mipData));
		batchEntry.hasCopyWork = true;

		// Copy queue's barrier bypasses normal TransitionResource bookkeeping - update tracked state directly.
		ResourceEntry &trackedEntry = resources_[handle];
		trackedEntry.currentLayout = ResourceLayout::Common;
		trackedEntry.currentSync = ResourceSync::Copy;
		trackedEntry.currentAccess = ResourceAccess::CopyDest;
	}

	return handle;
}

// Fills a staging buffer with the mips and records their copies into texture, leaving it in the common layout.
std::unique_ptr<D3D12Buffer> D3D12RenderContext::RecordTextureUpload(D3D12CommandList &cmdList,
																	 D3D12Texture *texture,
																	 const TextureDesc &desc,
																	 std::span<const TextureMipData> mipData)
{
	const DXGI_FORMAT dxgiFormat = static_cast<DXGI_FORMAT>(desc.format);

	std::vector<uint64_t> mipOffsets(mipData.size());
	std::vector<uint32_t> mipAlignedPitches(mipData.size());
	uint64_t totalStagingSize = 0;
	for (uint32_t m = 0; m < mipData.size(); ++m)
	{
		const uint32_t alignedPitch =
				static_cast<uint32_t>(AlignUp(mipData[m].rowPitch, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
		// Placed footprints must start on a 512-byte boundary, which a mip with an odd row count
		// (or a single row) would otherwise leave the next one off.
		totalStagingSize = AlignUp(totalStagingSize, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
		mipOffsets[m] = totalStagingSize;
		mipAlignedPitches[m] = alignedPitch;
		const uint32_t depth = std::max(1u, mipData[m].depth);
		totalStagingSize += static_cast<uint64_t>(alignedPitch) * mipData[m].rowCount * depth;
	}

	D3D12_RESOURCE_DESC1 stagingDesc = {};
	stagingDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	stagingDesc.Width = totalStagingSize;
	stagingDesc.Height = 1;
	stagingDesc.DepthOrArraySize = 1;
	stagingDesc.MipLevels = 1;
	stagingDesc.Format = DXGI_FORMAT_UNKNOWN;
	stagingDesc.SampleDesc = { 1, 0 };
	stagingDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	std::unique_ptr<D3D12Buffer> staging =
			device_->CreateBuffer(stagingDesc, D3D12_HEAP_TYPE_UPLOAD, D3D12_BARRIER_LAYOUT_UNDEFINED);
	staging->Map();
	uint8_t *stagingBase = static_cast<uint8_t *>(staging->GetMappedData());

	for (uint32_t m = 0; m < mipData.size(); ++m)
	{
		uint8_t *dst = stagingBase + mipOffsets[m];
		const uint8_t *src = static_cast<const uint8_t *>(mipData[m].pixels);
		const uint32_t depth = std::max(1u, mipData[m].depth);
		const uint32_t totalRows = mipData[m].rowCount * depth;
		for (uint32_t row = 0; row < totalRows; ++row)
			std::memcpy(dst + row * mipAlignedPitches[m], src + row * mipData[m].rowPitch, mipData[m].rowPitch);
	}
	staging->Unmap();

	// Copy-queue command lists only support COMMON as a texture layout (not COPY_DEST).
	cmdList.SetTextureBarrier(texture,
										  D3D12_BARRIER_LAYOUT_UNDEFINED,
										  D3D12_BARRIER_SYNC_NONE,
										  D3D12_BARRIER_ACCESS_NO_ACCESS,
										  D3D12_BARRIER_LAYOUT_COMMON,
										  D3D12_BARRIER_SYNC_COPY,
										  D3D12_BARRIER_ACCESS_COPY_DEST);

	ID3D12GraphicsCommandList *nativeCmdList = cmdList.GetNativeCommandList().Get();
	for (uint32_t m = 0; m < mipData.size(); ++m)
	{
		uint32_t mipWidth = std::max(1u, desc.width >> m);
		uint32_t mipHeight = std::max(1u, desc.height >> m);
		const uint32_t mipDepth = std::max(1u, mipData[m].depth);
		if (DirectX::IsCompressed(dxgiFormat))
		{
			// Block-compressed footprints cover whole 4x4 blocks, even for the mips below 4x4.
			mipWidth = static_cast<uint32_t>(AlignUp(mipWidth, 4));
			mipHeight = static_cast<uint32_t>(AlignUp(mipHeight, 4));
		}

		D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
		dstLoc.pResource = texture->GetResource();
		dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dstLoc.SubresourceIndex = m;

		if (mipDepth > 1)
		{
			// One CopyTextureRegion per depth slice: some drivers mishandle a single
			// placed-footprint copy whose Depth > 1, so each slice is addressed individually via
			// dstZ/srcBox instead of relying on the footprint's Depth field.
			for (uint32_t z = 0; z < mipDepth; ++z)
			{
				D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
				footprint.Offset =
						mipOffsets[m] + static_cast<uint64_t>(z) * mipAlignedPitches[m] * mipData[m].rowCount;
				footprint.Footprint.Format = dxgiFormat;
				footprint.Footprint.Width = mipWidth;
				footprint.Footprint.Height = mipHeight;
				footprint.Footprint.Depth = 1;
				footprint.Footprint.RowPitch = mipAlignedPitches[m];

				D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
				srcLoc.pResource = staging->GetResource();
				srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				srcLoc.PlacedFootprint = footprint;

				nativeCmdList->CopyTextureRegion(&dstLoc, 0, 0, z, &srcLoc, nullptr);
			}
		}
		else
		{
			D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
			footprint.Offset = mipOffsets[m];
			footprint.Footprint.Format = dxgiFormat;
			footprint.Footprint.Width = mipWidth;
			footprint.Footprint.Height = mipHeight;
			footprint.Footprint.Depth = 1;
			footprint.Footprint.RowPitch = mipAlignedPitches[m];

			D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
			srcLoc.pResource = staging->GetResource();
			srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			srcLoc.PlacedFootprint = footprint;

			nativeCmdList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
		}
	}
	return staging;
}

void D3D12RenderContext::EndUpload(UploadBatchHandle batch)
{
	auto batchIt = uploadBatches_.find(batch);
	if (batchIt == uploadBatches_.end())
	{
		throw std::runtime_error("EndUpload: invalid upload batch handle.");
	}
	UploadBatchEntry &entry = batchIt->second;

	entry.cmdList->EndCommandList();
	if (entry.hasCopyWork)
	{
		D3D12CommandList *cmds[] = { entry.cmdList.get() };
		const D3D12SubmitSyncInfo syncInfo = { .fence = entry.fence.get(), .signalValue = 1 };
		copyQueue_->ExecuteCommandLists(cmds, 1, syncInfo);
		entry.fence->Wait(1);
	}

	uploadBatches_.erase(batchIt);
}

namespace
{
	struct D3D12DetachedTexture : DetachedTexture
	{
		TextureDesc desc;
		std::unique_ptr<D3D12Texture> texture;
	};
} // namespace

std::unique_ptr<DetachedTexture> D3D12RenderContext::CreateDetachedTexture(const TextureDesc &desc,
																			std::span<const TextureMipData> mipData)
{
	// The device, its allocator and the copy queue are free-threaded; the command list and fence are this call's own.
	auto detached = std::make_unique<D3D12DetachedTexture>();
	detached->desc = desc;
	detached->texture = MakeTexture(desc);

	std::unique_ptr<D3D12CommandList> cmdList = device_->CreateCommandList(D3D12CommandListType::Copy);
	std::unique_ptr<D3D12Fence> fence = device_->CreateFence(0);
	cmdList->BeginCommandList();
	const std::unique_ptr<D3D12Buffer> staging = RecordTextureUpload(*cmdList, detached->texture.get(), desc, mipData);
	cmdList->EndCommandList();
	D3D12CommandList *cmds[] = { cmdList.get() };
	copyQueue_->ExecuteCommandLists(cmds, 1, { .fence = fence.get(), .signalValue = 1 });
	fence->Wait(1);
	return detached;
}

ResourceHandle D3D12RenderContext::AttachTexture(std::unique_ptr<DetachedTexture> texture, ResourceViewType viewType)
{
	auto &detached = static_cast<D3D12DetachedTexture &>(*texture);
	const ResourceHandle handle = RegisterTexture(std::move(detached.texture), detached.desc, viewType);
	// As the copy queue left it.
	ResourceEntry &entry = resources_[handle];
	entry.currentLayout = ResourceLayout::Common;
	entry.currentSync = ResourceSync::Copy;
	entry.currentAccess = ResourceAccess::CopyDest;
	return handle;
}

ResourceHandle D3D12RenderContext::CreateUploadBuffer(const BufferDesc &desc,
														ResourceViewType viewType,
														const void *initialData)
{
	const uint64_t alignedSize = AlignUp(desc.sizeInBytes, 256);

	D3D12_RESOURCE_DESC1 resourceDesc = {};
	resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	resourceDesc.Width = alignedSize;
	resourceDesc.Height = 1;
	resourceDesc.DepthOrArraySize = 1;
	resourceDesc.MipLevels = 1;
	resourceDesc.Format = DXGI_FORMAT_UNKNOWN;
	resourceDesc.SampleDesc = { 1, 0 };
	resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	resourceDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

	std::unique_ptr<D3D12Buffer> buffer =
			device_->CreateBuffer(resourceDesc, D3D12_HEAP_TYPE_GPU_UPLOAD, D3D12_BARRIER_LAYOUT_UNDEFINED);
	if (!desc.debugName.empty())
	{
		buffer->SetName(desc.debugName);
	}

	buffer->Map();
	if (initialData)
	{
		std::memcpy(buffer->GetMappedData(), initialData, desc.sizeInBytes);
	}

	const DescriptorHandle descriptorIndex = CreateBufferViewDescriptor(buffer.get(), viewType, desc.sizeInBytes, desc.structureByteStride);

	const ResourceHandle handle = nextResourceHandle_++;
	ResourceEntry &entry = resources_[handle];
	entry.mappedData = buffer->GetMappedData();
	entry.resourcePtr = buffer.get();
	entry.ownedResource = std::move(buffer);
	entry.isBuffer = true;
	entry.descriptorIndex = descriptorIndex;
	entry.currentLayout = ResourceLayout::Undefined;
	entry.currentSync = ResourceSync::None;
	entry.currentAccess = ResourceAccess::NoAccess;

	return handle;
}

void D3D12RenderContext::UpdateUploadBuffer(ResourceHandle handle,
											const void *data,
											uint64_t offset,
											uint64_t sizeInBytes)
{
	auto it = resources_.find(handle);
	if (it == resources_.end())
	{
		throw std::runtime_error("Invalid resource handle.");
	}

	if (!it->second.mappedData)
	{
		throw std::runtime_error("UpdateUploadBuffer: resource is not a persistently-mapped upload buffer.");
	}

	uint8_t *destination = static_cast<uint8_t *>(it->second.mappedData) + offset;
	const uint8_t *source = static_cast<const uint8_t *>(data);
	// A large write in parallel chunks: one thread falls well short of what write-combined memory takes.
	constexpr uint64_t kChunk = 2ull << 20;
	if (sizeInBytes < 4 * kChunk)
	{
		std::memcpy(destination, source, sizeInBytes);
		return;
	}
	std::vector<uint64_t> chunks((sizeInBytes + kChunk - 1) / kChunk);
	std::iota(chunks.begin(), chunks.end(), uint64_t{ 0 });
	std::for_each(std::execution::par,
				  chunks.begin(),
				  chunks.end(),
				  [&](uint64_t chunk)
				  {
					  const uint64_t begin = chunk * kChunk;
					  std::memcpy(destination + begin, source + begin, std::min(kChunk, sizeInBytes - begin));
				  });
}

void D3D12RenderContext::CopyTexture(ResourceHandle dstHandle, ResourceHandle srcHandle)
{
	auto dstIt = resources_.find(dstHandle);
	auto srcIt = resources_.find(srcHandle);
	if (dstIt == resources_.end() || srcIt == resources_.end())
	{
		throw std::runtime_error("CopyTexture: invalid resource handle.");
	}

	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->CopyResource(dstIt->second.resourcePtr, srcIt->second.resourcePtr);
}

void D3D12RenderContext::CopyBufferRegion(ResourceHandle dstHandle,
										  uint64_t dstOffset,
										  ResourceHandle srcHandle,
										  uint64_t srcOffset,
										  uint64_t sizeInBytes)
{
	auto dstIt = resources_.find(dstHandle);
	auto srcIt = resources_.find(srcHandle);
	if (dstIt == resources_.end() || srcIt == resources_.end())
	{
		throw std::runtime_error("CopyBufferRegion: invalid resource handle.");
	}

	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->CopyBufferRegion(
			dstIt->second.resourcePtr, dstOffset, srcIt->second.resourcePtr, srcOffset, sizeInBytes);
}

std::unique_ptr<ITextureCompressor> D3D12RenderContext::CreateTextureCompressor()
{
	return std::make_unique<D3D12TextureCompressor>(device_.get(), computeQueue_.get());
}

ResourceHandle D3D12RenderContext::CreateConstantBuffer(uint64_t sizeInBytes, const std::string &debugName)
{
	const uint64_t alignedSize = (sizeInBytes + 255) & ~255ull;

	D3D12_RESOURCE_DESC1 resourceDesc = {};
	resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	resourceDesc.Width = alignedSize;
	resourceDesc.Height = 1;
	resourceDesc.DepthOrArraySize = 1;
	resourceDesc.MipLevels = 1;
	resourceDesc.Format = DXGI_FORMAT_UNKNOWN;
	resourceDesc.SampleDesc = { 1, 0 };
	resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	resourceDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

	std::unique_ptr<D3D12Buffer> buffer =
			device_->CreateBuffer(resourceDesc, D3D12_HEAP_TYPE_GPU_UPLOAD, D3D12_BARRIER_LAYOUT_UNDEFINED);
	if (!debugName.empty())
	{
		buffer->SetName(debugName);
	}

	buffer->Map();

	const DescriptorHandle descriptorIndex = CreateBufferViewDescriptor(buffer.get(), ResourceViewType::ConstantBuffer, alignedSize, 0);

	const ResourceHandle handle = nextResourceHandle_++;
	ResourceEntry &entry = resources_[handle];
	entry.mappedData = buffer->GetMappedData();
	entry.resourcePtr = buffer.get();
	entry.ownedResource = std::move(buffer);
	entry.isBuffer = true;
	entry.descriptorIndex = descriptorIndex;
	entry.currentLayout = ResourceLayout::Undefined;
	entry.currentSync = ResourceSync::None;
	entry.currentAccess = ResourceAccess::NoAccess;

	return handle;
}

void D3D12RenderContext::UpdateConstantBuffer(ResourceHandle handle, const void *data, uint64_t sizeInBytes)
{
	auto it = resources_.find(handle);
	if (it == resources_.end())
	{
		throw std::runtime_error("Invalid resource handle.");
	}

	if (!it->second.mappedData)
	{
		throw std::runtime_error("UpdateConstantBuffer: resource is not a persistently-mapped constant buffer.");
	}

	std::memcpy(it->second.mappedData, data, sizeInBytes);
}

ResourceViewInfo D3D12RenderContext::GetResourceViewInfo(ResourceHandle handle) const
{
	auto it = resources_.find(handle);
	if (it == resources_.end())
	{
		throw std::runtime_error("Invalid resource handle.");
	}

	const ResourceEntry &entry = it->second;
	if (entry.descriptorIndex == InvalidDescriptorHandle)
	{
		ResourceViewInfo info;
		info.handle = handle; // view-less resource, e.g. a readback buffer
		return info;
	}
	const CPUDescriptorHandle cpuHandle = resourceDescriptorHeap_->GetCPUDescriptorHandle(entry.descriptorIndex);
	const GPUDescriptorHandle gpuHandle = resourceDescriptorHeap_->GetGPUDescriptorHandle(entry.descriptorIndex);

	ResourceViewInfo info;
	info.handle = handle;
	info.descriptorIndex = entry.descriptorIndex;
	info.cpuDescriptorHandle = cpuHandle.ptr;
	info.gpuDescriptorHandle = gpuHandle.ptr;
	return info;
}

Resource D3D12RenderContext::GetResource(ResourceHandle handle) const
{
	auto it = resources_.find(handle);
	if (it == resources_.end())
	{
		throw std::runtime_error("Invalid resource handle.");
	}

	return Resource{ it->second.resourcePtr, it->second.isBuffer ? ResourceKind::Buffer : ResourceKind::Texture };
}

TextureDesc D3D12RenderContext::GetTextureDesc(ResourceHandle handle) const
{
	auto it = resources_.find(handle);
	if (it == resources_.end() || it->second.isBuffer)
	{
		throw std::runtime_error("GetTextureDesc: invalid or non-texture resource handle.");
	}
	const D3D12_RESOURCE_DESC native = it->second.resourcePtr->GetResource()->GetDesc();
	TextureDesc desc;
	desc.dimension = native.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D	  ? TextureDimension::Texture1D
					 : native.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? TextureDimension::Texture3D
																			  : TextureDimension::Texture2D;
	desc.width = static_cast<uint>(native.Width);
	desc.height = native.Height;
	desc.depthOrArraySize = native.DepthOrArraySize;
	desc.mipLevels = native.MipLevels;
	desc.format = static_cast<Format>(native.Format);
	return desc;
}

void D3D12RenderContext::TransitionResource(ResourceHandle handle,
											ResourceLayout newLayout,
											ResourceSync newSync,
											ResourceAccess newAccess)
{
	auto it = resources_.find(handle);
	if (it == resources_.end())
	{
		throw std::runtime_error("Invalid resource handle.");
	}

	ResourceEntry &entry = it->second;
	auto &frameResources = perFrameResources_[currentFrameIndex_];

	if (entry.isBuffer)
	{
		RecordingList(frameResources)->SetBufferBarrier(entry.resourcePtr,
															 static_cast<D3D12_BARRIER_SYNC>(entry.currentSync),
															 static_cast<D3D12_BARRIER_ACCESS>(entry.currentAccess),
															 static_cast<D3D12_BARRIER_SYNC>(newSync),
															 static_cast<D3D12_BARRIER_ACCESS>(newAccess));
	}
	else
	{
		RecordingList(frameResources)->SetTextureBarrier(entry.resourcePtr,
															  static_cast<D3D12_BARRIER_LAYOUT>(entry.currentLayout),
															  static_cast<D3D12_BARRIER_SYNC>(entry.currentSync),
															  static_cast<D3D12_BARRIER_ACCESS>(entry.currentAccess),
															  static_cast<D3D12_BARRIER_LAYOUT>(newLayout),
															  static_cast<D3D12_BARRIER_SYNC>(newSync),
															  static_cast<D3D12_BARRIER_ACCESS>(newAccess));
	}

	entry.currentLayout = newLayout;
	entry.currentSync = newSync;
	entry.currentAccess = newAccess;
}

void D3D12RenderContext::GlobalBarrier(ResourceSync syncBefore,
									   ResourceAccess accessBefore,
									   ResourceSync syncAfter,
									   ResourceAccess accessAfter)
{
	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->SetGlobalBarrier(static_cast<D3D12_BARRIER_SYNC>(syncBefore),
														 static_cast<D3D12_BARRIER_ACCESS>(accessBefore),
														 static_cast<D3D12_BARRIER_SYNC>(syncAfter),
														 static_cast<D3D12_BARRIER_ACCESS>(accessAfter));
}

void D3D12RenderContext::DestroyResource(ResourceHandle handle)
{
	auto it = resources_.find(handle);
	if (it == resources_.end())
	{
		return;
	}

	resourceDescriptorHeap_->FreeResource(it->second.descriptorIndex);
	resources_.erase(it);
}

void D3D12RenderContext::SwapTextures(ResourceHandle a, ResourceHandle b)
{
	ResourceEntry &first = resources_.at(a);
	ResourceEntry &second = resources_.at(b);
	if (first.isBuffer || second.isBuffer || !first.ownedResource || !second.ownedResource)
	{
		throw std::runtime_error("SwapTextures: both handles must own a texture.");
	}
	std::swap(first.ownedResource, second.ownedResource);
	std::swap(first.resourcePtr, second.resourcePtr);
	std::swap(first.currentLayout, second.currentLayout);
	std::swap(first.currentSync, second.currentSync);
	std::swap(first.currentAccess, second.currentAccess);

	// Each view follows its texture, through a scratch slot of the CPU staging heap.
	ID3D12Device *device = device_->GetNativeDevice().Get();
	const D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	const DescriptorHandle scratch = resourceDescriptorHeap_->AllocateDescriptor();
	const CPUDescriptorHandle viewA = resourceDescriptorHeap_->GetCPUDescriptorHandle(first.descriptorIndex);
	const CPUDescriptorHandle viewB = resourceDescriptorHeap_->GetCPUDescriptorHandle(second.descriptorIndex);
	const CPUDescriptorHandle temp = resourceDescriptorHeap_->GetCPUDescriptorHandle(scratch);
	device->CopyDescriptorsSimple(1, temp, viewA, type);
	device->CopyDescriptorsSimple(1, viewA, viewB, type);
	device->CopyDescriptorsSimple(1, viewB, temp, type);
	resourceDescriptorHeap_->FreeResource(scratch);
	resourceDescriptorHeap_->MarkDirty(first.descriptorIndex);
	resourceDescriptorHeap_->MarkDirty(second.descriptorIndex);
}

void D3D12RenderContext::ResizeSwapchain(uint width, uint height, bool useHDR)
{
	if (width == 0 || height == 0)
	{
		return;
	}
	WaitForGPUIdle();
	// The swapchain can only resize once nothing refers to its buffers.
	for (ResourceHandle handle: backBufferHandles_)
	{
		DestroyResource(handle);
	}
	backBufferHandles_.clear();
	useHDR_ = swapchain_->Reconfigure(width, height, useHDR);
	windowWidth_ = width;
	windowHeight_ = height;
	RegisterSwapchainBackBuffers();
}

void D3D12RenderContext::RegisterSwapchainBackBuffers()
{
	for (ResourceHandle handle: backBufferHandles_)
	{
		DestroyResource(handle);
	}
	backBufferHandles_.clear();

	const auto backBufferFormat = static_cast<Format>(swapchain_->GetBackBufferFormat());

	auto &backBuffers = swapchain_->GetBackBuffers();
	backBufferHandles_.reserve(backBuffers.size());

	for (auto &backBuffer: backBuffers)
	{
		TextureViewDesc viewDesc;
		viewDesc.format = backBufferFormat;
		const DescriptorHandle descriptorIndex = CreateTextureViewDescriptor(backBuffer.get(), viewDesc);

		const ResourceHandle handle = nextResourceHandle_++;
		ResourceEntry &entry = resources_[handle];
		entry.resourcePtr = backBuffer.get(); // non-owning: D3D12Swapchain retains ownership
		entry.isBuffer = false;
		entry.descriptorIndex = descriptorIndex;
		entry.currentLayout = ResourceLayout::Present;
		entry.currentSync = ResourceSync::All;
		entry.currentAccess = ResourceAccess::Common;

		backBufferHandles_.push_back(handle);
	}
}

ResourceHandle D3D12RenderContext::RegisterResource(std::unique_ptr<D3D12Resource> resource,
													bool isBuffer,
													DescriptorHandle descriptorIndex,
													void *mappedData)
{
	const ResourceHandle handle = nextResourceHandle_++;
	ResourceEntry &entry = resources_[handle];
	entry.resourcePtr = resource.get();
	entry.ownedResource = std::move(resource);
	entry.isBuffer = isBuffer;
	entry.mappedData = mappedData;
	entry.descriptorIndex = descriptorIndex;
	entry.currentLayout = ResourceLayout::Undefined;
	entry.currentSync = ResourceSync::None;
	entry.currentAccess = ResourceAccess::NoAccess;
	return handle;
}

void D3D12RenderContext::RecordBarriers(std::span<const ResourceTransitionDesc> barriers)
{
	if (barriers.empty())
	{
		return;
	}

	std::vector<D3D12_GLOBAL_BARRIER> globalBarriers;
	std::vector<D3D12_BUFFER_BARRIER> bufferBarriers;
	std::vector<D3D12_TEXTURE_BARRIER> textureBarriers;

	for (const ResourceTransitionDesc &barrier: barriers)
	{
		const auto syncBefore = static_cast<D3D12_BARRIER_SYNC>(barrier.syncBefore);
		const auto syncAfter = static_cast<D3D12_BARRIER_SYNC>(barrier.syncAfter);
		const auto accessBefore = static_cast<D3D12_BARRIER_ACCESS>(barrier.accessBefore);
		const auto accessAfter = static_cast<D3D12_BARRIER_ACCESS>(barrier.accessAfter);

		if (barrier.resource == InvalidResourceHandle)
		{
			globalBarriers.push_back({ syncBefore, syncAfter, accessBefore, accessAfter });
			continue;
		}

		auto it = resources_.find(barrier.resource);
		if (it == resources_.end())
		{
			throw std::runtime_error("RecordBarriers: invalid resource handle.");
		}
		ResourceEntry &entry = it->second;

		if (entry.isBuffer)
		{
			D3D12_BUFFER_BARRIER b = {};
			b.SyncBefore = syncBefore;
			b.SyncAfter = syncAfter;
			b.AccessBefore = accessBefore;
			b.AccessAfter = accessAfter;
			b.pResource = entry.resourcePtr->GetResource();
			b.Offset = 0;
			b.Size = UINT64_MAX;
			bufferBarriers.push_back(b);
		}
		else
		{
			D3D12_TEXTURE_BARRIER b = {};
			b.SyncBefore = syncBefore;
			b.SyncAfter = syncAfter;
			b.AccessBefore = accessBefore;
			b.AccessAfter = accessAfter;
			b.LayoutBefore = static_cast<D3D12_BARRIER_LAYOUT>(barrier.layoutBefore);
			b.LayoutAfter = static_cast<D3D12_BARRIER_LAYOUT>(barrier.layoutAfter);
			b.pResource = entry.resourcePtr->GetResource();
			if (barrier.subresource == UINT32_MAX)
			{
				b.Subresources.IndexOrFirstMipLevel = 0xffffffff; // every subresource
			}
			else
			{
				const D3D12_RESOURCE_DESC native = b.pResource->GetDesc();
				D3D12_FEATURE_DATA_FORMAT_INFO formatInfo = { native.Format, 1 };
				device_->GetNativeDevice()->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &formatInfo, sizeof(formatInfo));
				b.Subresources.IndexOrFirstMipLevel = barrier.subresource;
				b.Subresources.NumMipLevels = 1;
				b.Subresources.FirstArraySlice = 0;
				b.Subresources.NumArraySlices =
						native.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : native.DepthOrArraySize;
				b.Subresources.FirstPlane = 0;
				b.Subresources.NumPlanes = formatInfo.PlaneCount;
			}
			// Render targets and depth buffers must be initialised before first use; a discard from
			// UNDEFINED does that, which matters for placed (aliased) resources.
			if (barrier.layoutBefore == ResourceLayout::Undefined &&
				(barrier.layoutAfter == ResourceLayout::RenderTarget ||
				 barrier.layoutAfter == ResourceLayout::DepthStencilWrite))
			{
				b.Flags = D3D12_TEXTURE_BARRIER_FLAG_DISCARD;
			}
			textureBarriers.push_back(b);
			// One state is tracked per texture, so a mip barrier sets it too: end with every mip in one state.
			entry.currentLayout = barrier.layoutAfter;
		}
		entry.currentSync = barrier.syncAfter;
		entry.currentAccess = barrier.accessAfter;
	}

	D3D12_BARRIER_GROUP groups[3] = {};
	uint32_t groupCount = 0;
	if (!globalBarriers.empty())
	{
		groups[groupCount].Type = D3D12_BARRIER_TYPE_GLOBAL;
		groups[groupCount].NumBarriers = static_cast<UINT32>(globalBarriers.size());
		groups[groupCount].pGlobalBarriers = globalBarriers.data();
		++groupCount;
	}
	if (!bufferBarriers.empty())
	{
		groups[groupCount].Type = D3D12_BARRIER_TYPE_BUFFER;
		groups[groupCount].NumBarriers = static_cast<UINT32>(bufferBarriers.size());
		groups[groupCount].pBufferBarriers = bufferBarriers.data();
		++groupCount;
	}
	if (!textureBarriers.empty())
	{
		groups[groupCount].Type = D3D12_BARRIER_TYPE_TEXTURE;
		groups[groupCount].NumBarriers = static_cast<UINT32>(textureBarriers.size());
		groups[groupCount].pTextureBarriers = textureBarriers.data();
		++groupCount;
	}

	auto &frameResources = perFrameResources_[currentFrameIndex_];
	RecordingList(frameResources)->SetBarriers(groupCount, groups);
}

ResourceState D3D12RenderContext::GetResourceState(ResourceHandle handle) const
{
	auto it = resources_.find(handle);
	if (it == resources_.end())
	{
		throw std::runtime_error("GetResourceState: invalid resource handle.");
	}
	return ResourceState{ it->second.currentLayout, it->second.currentSync, it->second.currentAccess };
}

static ResourceAllocationInfo QueryAllocationInfo(ID3D12Device *device, const D3D12_RESOURCE_DESC1 &desc)
{
	Microsoft::WRL::ComPtr<ID3D12Device8> device8;
	if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device8))))
	{
		throw std::runtime_error("GetResourceAllocationInfo: ID3D12Device8 is not available.");
	}
	const D3D12_RESOURCE_ALLOCATION_INFO info = device8->GetResourceAllocationInfo2(0, 1, &desc, nullptr);
	return ResourceAllocationInfo{ info.SizeInBytes, info.Alignment };
}

ResourceAllocationInfo D3D12RenderContext::GetTextureAllocationInfo(const TextureDesc &desc) const
{
	return QueryAllocationInfo(device_->GetNativeDevice().Get(), MakeTextureResourceDesc(desc));
}

ResourceAllocationInfo D3D12RenderContext::GetBufferAllocationInfo(const BufferDesc &desc) const
{
	return QueryAllocationInfo(device_->GetNativeDevice().Get(), MakeBufferResourceDesc(desc));
}

MemoryHeapHandle D3D12RenderContext::CreateMemoryHeap(uint64_t sizeInBytes, const std::string &debugName)
{
	D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
	device_->GetNativeDevice()->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
	if (options.ResourceHeapTier < D3D12_RESOURCE_HEAP_TIER_2)
	{
		throw std::runtime_error("CreateMemoryHeap: resource heap tier 2 is required to mix buffers and textures.");
	}

	constexpr uint64_t kHeapAlignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT; // 64 KiB

	D3D12MA::ALLOCATION_DESC allocDesc = {};
	allocDesc.HeapType = D3D12_HEAP_TYPE_DEFAULT;
	allocDesc.ExtraHeapFlags = D3D12_HEAP_FLAG_ALLOW_ALL_BUFFERS_AND_TEXTURES;

	D3D12_RESOURCE_ALLOCATION_INFO allocInfo = {};
	allocInfo.SizeInBytes = AlignUp(std::max<uint64_t>(sizeInBytes, 1), kHeapAlignment);
	allocInfo.Alignment = kHeapAlignment;

	Microsoft::WRL::ComPtr<D3D12MA::Allocation> allocation;
	const HRESULT hr = device_->GetMemoryAllocator()->AllocateMemory(&allocDesc, &allocInfo, &allocation);
	if (FAILED(hr))
	{
		throw std::runtime_error("CreateMemoryHeap: AllocateMemory failed.");
	}
	if (!debugName.empty())
	{
		const std::wstring wideName(debugName.begin(), debugName.end());
		allocation->SetName(wideName.c_str());
	}

	const MemoryHeapHandle handle = nextMemoryHeapHandle_++;
	memoryHeaps_[handle] = std::move(allocation);
	return handle;
}

void D3D12RenderContext::DestroyMemoryHeap(MemoryHeapHandle heap)
{
	memoryHeaps_.erase(heap);
}

ResourceHandle D3D12RenderContext::CreatePlacedTexture(MemoryHeapHandle heap,
													   uint64_t offset,
														 const TextureDesc &desc,
														 ResourceViewType viewType)
{
	auto it = memoryHeaps_.find(heap);
	if (it == memoryHeaps_.end())
	{
		throw std::runtime_error("CreatePlacedTexture: invalid memory heap handle.");
	}

	const D3D12_RESOURCE_DESC1 resourceDesc = MakeTextureResourceDesc(desc);
	D3D12_CLEAR_VALUE clearValue;
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	const HRESULT hr = device_->GetMemoryAllocator()->CreateAliasingResource2(it->second.Get(),
																			  offset,
																			  &resourceDesc,
																			  D3D12_BARRIER_LAYOUT_UNDEFINED,
																			  MakeClearValue(desc, resourceDesc, clearValue),
																			  0,
																			  nullptr,
																			  IID_PPV_ARGS(&resource));
	if (FAILED(hr))
	{
		throw std::runtime_error("CreatePlacedTexture: CreateAliasingResource2 failed.");
	}

	auto texture = std::make_unique<D3D12Texture>(resource);
	texture->SetName(desc.debugName);
	TextureViewDesc viewDesc;
	viewDesc.format = desc.format;
	viewDesc.viewType = viewType;
	viewDesc.dimension = desc.dimension;
	const DescriptorHandle descriptorIndex = CreateTextureViewDescriptor(texture.get(), viewDesc);
	return RegisterResource(std::move(texture), false, descriptorIndex);
}

ResourceHandle D3D12RenderContext::CreatePlacedBuffer(MemoryHeapHandle heap,
													  uint64_t offset,
														const BufferDesc &desc,
														ResourceViewType viewType)
{
	auto it = memoryHeaps_.find(heap);
	if (it == memoryHeaps_.end())
	{
		throw std::runtime_error("CreatePlacedBuffer: invalid memory heap handle.");
	}

	const D3D12_RESOURCE_DESC1 resourceDesc = MakeBufferResourceDesc(desc);
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	const HRESULT hr = device_->GetMemoryAllocator()->CreateAliasingResource2(it->second.Get(),
																			  offset,
																			  &resourceDesc,
																			  D3D12_BARRIER_LAYOUT_UNDEFINED,
																			  nullptr,
																			  0,
																			  nullptr,
																			  IID_PPV_ARGS(&resource));
	if (FAILED(hr))
	{
		throw std::runtime_error("CreatePlacedBuffer: CreateAliasingResource2 failed.");
	}

	auto buffer = std::make_unique<D3D12Buffer>(resource);
	buffer->SetName(desc.debugName);
	const DescriptorHandle descriptorIndex = CreateBufferViewDescriptor(
			buffer.get(), viewType, desc.sizeInBytes, desc.structureByteStride, HoldsAccelerationStructure(desc));
	return RegisterResource(std::move(buffer), true, descriptorIndex);
}

ResourceHandle D3D12RenderContext::CreateReadbackBuffer(const BufferDesc &desc)
{
	BufferDesc readbackDesc = desc;
	readbackDesc.usageFlags = ResourceUsageFlags::None; // readback heaps allow no UAV/RT flags
	const D3D12_RESOURCE_DESC1 resourceDesc = MakeBufferResourceDesc(readbackDesc);

	std::unique_ptr<D3D12Buffer> buffer =
			device_->CreateBuffer(resourceDesc, D3D12_HEAP_TYPE_READBACK, D3D12_BARRIER_LAYOUT_UNDEFINED);
	buffer->SetName(desc.debugName);

	void *mapped = nullptr;
	const D3D12_RANGE readRange = { 0, static_cast<SIZE_T>(desc.sizeInBytes) };
	if (FAILED(buffer->GetResource()->Map(0, &readRange, &mapped)))
	{
		throw std::runtime_error("CreateReadbackBuffer: Map failed.");
	}
	return RegisterResource(std::move(buffer), true, InvalidDescriptorHandle, mapped);
}

void D3D12RenderContext::ReadReadbackBuffer(ResourceHandle handle, void *dst, uint64_t offset, uint64_t sizeInBytes) const
{
	auto it = resources_.find(handle);
	if (it == resources_.end() || !it->second.mappedData)
	{
		throw std::runtime_error("ReadReadbackBuffer: not a readback buffer.");
	}
	std::memcpy(dst, static_cast<const uint8_t *>(it->second.mappedData) + offset, sizeInBytes);
}
