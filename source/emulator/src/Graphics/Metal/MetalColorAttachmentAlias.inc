// Dynamic rendering can bind one guest color surface twice with independent MRT
// blend state. Metal validates native attachment identity before seeing a draw.
using Lumen::MetalVulkan::MetalColorAlias;

bool IsUnswizzledColorView(VkImageView view)
{
	const auto c = view->components;
	return (c.r == VK_COMPONENT_SWIZZLE_IDENTITY || c.r == VK_COMPONENT_SWIZZLE_R) &&
	       (c.g == VK_COMPONENT_SWIZZLE_IDENTITY || c.g == VK_COMPONENT_SWIZZLE_G) &&
	       (c.b == VK_COMPONENT_SWIZZLE_IDENTITY || c.b == VK_COMPONENT_SWIZZLE_B) &&
	       (c.a == VK_COMPONENT_SWIZZLE_IDENTITY || c.a == VK_COMPONENT_SWIZZLE_A);
}

VkResult CopyAliasToScratch(id<MTLCommandBuffer> command, const MetalColorAlias& alias)
{
	auto blit = [command blitCommandEncoder];
	if (blit == nil) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
	if (Lumen::MetalVulkan::MetalEncoderTraceEnabled()) blit.label = @"alias-color-copy";
	[blit copyFromTexture:alias.realBits sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
	    sourceSize:MTLSizeMake(alias.realBits.width, alias.realBits.height, 1) toTexture:alias.scratchBits
	    destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
	[blit endEncoding];
	return VK_SUCCESS;
}

VkResult PrepareColorAlias(Lumen::MetalVulkan::EncodingContext& context, MTLRenderPassDescriptor* pass,
                           const std::vector<VkRenderingAttachmentInfo>& colors, uint32_t layers)
{
	for (size_t j = 1; j < colors.size(); ++j)
	{
		const auto second = colors[j].imageView;
		if (!second) continue;
		for (size_t i = 0; i < j; ++i)
		{
			const auto first = colors[i].imageView;
			if (!first || first->image != second->image || first->range.baseMipLevel != second->range.baseMipLevel)
				continue;
			const uint32_t firstLayer = first->range.baseArrayLayer, secondLayer = second->range.baseArrayLayer;
			if (uint64_t(firstLayer) + layers <= secondLayer || uint64_t(secondLayer) + layers <= firstLayer)
				continue;
			auto& alias = context.colorAlias;
			if (alias.view || layers != 1 || firstLayer != secondLayer ||
			    first->image->imageType != VK_IMAGE_TYPE_2D || first->image->samples != VK_SAMPLE_COUNT_1_BIT ||
			    !IsUnswizzledColorView(first) || !IsUnswizzledColorView(second) ||
			    first->format != VK_FORMAT_R16G16B16A16_SFLOAT || first->format != second->format ||
			    colors[i].resolveMode != VK_RESOLVE_MODE_NONE || colors[j].resolveMode != VK_RESOLVE_MODE_NONE ||
			    colors[i].loadOp != colors[j].loadOp || colors[i].storeOp != colors[j].storeOp ||
			    (colors[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && std::memcmp(&colors[i].clearValue.color,
			        &colors[j].clearValue.color, sizeof(VkClearColorValue)) != 0))
				return VK_ERROR_FEATURE_NOT_PRESENT;
			auto device = first->device->metalDevice;
			auto base = first->image->metalTexture;
			auto realBits = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA16Uint textureType:MTLTextureType2D
			    levels:NSMakeRange(first->range.baseMipLevel,1) slices:NSMakeRange(firstLayer,1)];
			if (realBits == nil) return VK_ERROR_FORMAT_NOT_SUPPORTED;
			auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
			    width:realBits.width height:realBits.height mipmapped:NO];
			descriptor.storageMode = MTLStorageModePrivate;
			descriptor.usage = MTLTextureUsagePixelFormatView | MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
			auto scratch = [device newTextureWithDescriptor:descriptor];
			if (scratch == nil) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
			auto scratchBits = [scratch newTextureViewWithPixelFormat:MTLPixelFormatRGBA16Uint];
			if (scratchBits == nil) return VK_ERROR_FORMAT_NOT_SUPPORTED;
			alias.view = first;
			alias.primary = i;
			alias.secondary = j;
			alias.realBits = realBits;
			alias.scratchBits = scratchBits;
			auto attachment = pass.colorAttachments[j];
			attachment.texture = scratch;
			attachment.slice = attachment.level = attachment.depthPlane = 0;
			if (colors[j].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD)
			{
				const auto result = CopyAliasToScratch(context.commandBuffer, alias);
				if (result != VK_SUCCESS) return result;
			}
		}
	}
	return VK_SUCCESS;
}

id<MTLRenderPipelineState> ColorAliasMergePipeline(VkDevice device, MTLColorWriteMask mask)
{
	std::lock_guard lock(device->mutex);
	auto& pipeline = device->colorAliasMerge[static_cast<NSUInteger>(mask)];
	if (pipeline != nil) return pipeline;
	NSError* error = nil;
	if (device->colorAliasLibrary == nil)
	{
		NSString* source = @"#include <metal_stdlib>\nusing namespace metal;\n"
		    "vertex float4 alias_vs(uint i [[vertex_id]]) { float2 p=float2((i<<1)&2, i&2);return float4(p*2.0-1.0,0,1); }\n"
		    "fragment uint4 alias_fs(float4 p [[position]], texture2d<uint,access::read> bits [[texture(0)]]) {return bits.read(uint2(p.xy));}";
		device->colorAliasLibrary = [device->metalDevice newLibraryWithSource:source options:nil error:&error];
		if (device->colorAliasLibrary == nil) { PrintMetalError("color alias merge shaders",error); return nil; }
	}
	auto descriptor = [MTLRenderPipelineDescriptor new];
	descriptor.vertexFunction = [device->colorAliasLibrary newFunctionWithName:@"alias_vs"];
	descriptor.fragmentFunction = [device->colorAliasLibrary newFunctionWithName:@"alias_fs"];
	descriptor.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
	descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Uint;
	descriptor.colorAttachments[0].writeMask = mask;
	pipeline = [device->metalDevice newRenderPipelineStateWithDescriptor:descriptor error:&error];
	if (pipeline == nil) PrintMetalError("color alias channel merge",error);
	return pipeline;
}

VkResult MergeColorAlias(Lumen::MetalVulkan::EncodingContext& context)
{
	const auto& alias = context.colorAlias;
	const auto mask = alias.written[1];
	if (!mask) return VK_SUCCESS;
	const auto pipeline = ColorAliasMergePipeline(alias.view->device,mask);
	if (pipeline == nil) return VK_ERROR_INVALID_SHADER_NV;
	auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
	pass.colorAttachments[0].texture = alias.realBits;
	pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
	pass.colorAttachments[0].storeAction = MTLStoreActionStore;
	auto encoder = [context.commandBuffer renderCommandEncoderWithDescriptor:pass];
	if (encoder == nil) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
	if (context.traceId) encoder.label = @"alias-color-merge";
	[encoder setRenderPipelineState:pipeline];
	const auto& area = context.retainedRenderArea;
	[encoder setScissorRect:MTLScissorRect{NSUInteger(area.offset.x),NSUInteger(area.offset.y),
	                                      area.extent.width,area.extent.height}];
	[encoder setFragmentTexture:alias.scratchBits atIndex:0];
	[encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	[encoder endEncoding];
	return VK_SUCCESS;
}

VkResult TrackColorAliasDraw(Lumen::MetalVulkan::EncodingContext& context, const ReplayState& state)
{
	auto& alias = context.colorAlias;
	if (!alias.view || !state.colorWriteEnabled) return VK_SUCCESS;
	const auto colors = state.graphicsPipeline->renderDescriptor.colorAttachments;
	MTLColorWriteMask write[2] = {}, read[2] = {};
	for (NSUInteger slot = 0; slot < 2; ++slot)
	{
		const auto attachment = colors[slot ? alias.secondary : alias.primary];
		write[slot] = attachment.writeMask;
		if ((write[slot] & (MTLColorWriteMaskRed | MTLColorWriteMaskGreen | MTLColorWriteMaskBlue)) &&
		    attachment.blendingEnabled && attachment.rgbBlendOperation != MTLBlendOperationMin &&
		    attachment.rgbBlendOperation != MTLBlendOperationMax)
		{
			for (const auto factor : {attachment.sourceRGBBlendFactor, attachment.destinationRGBBlendFactor})
				if (factor == MTLBlendFactorDestinationAlpha || factor == MTLBlendFactorOneMinusDestinationAlpha ||
				    factor == MTLBlendFactorSourceAlphaSaturated) read[slot] |= MTLColorWriteMaskAlpha;
		}
	}
	// Overlapping primitives in one draw can observe destination alpha
	// written earlier in that draw. Two physical attachments cannot model it.
	if ((write[0] & write[1]) || (read[0] & write[1]) || (read[1] & write[0]))
		return VK_ERROR_FEATURE_NOT_PRESENT;
	if (((write[0] | read[0]) & alias.written[1]) || ((write[1] | read[1]) & alias.written[0]))
	{
		// A channel changes ownership between draws. Store every attachment
		// and start the next encoder with both color views holding the same bits.
		MTLRenderPassDescriptor* pass = [context.retainedRenderDescriptor copy];
		Lumen::MetalVulkan::EndRenderEncoding(context,true);
		if (const auto merged = MergeColorAlias(context); merged != VK_SUCCESS) return merged;
		if (const auto copied = CopyAliasToScratch(context.commandBuffer,alias); copied != VK_SUCCESS) return copied;
		for (NSUInteger i = 0; i < 8; ++i)
			if (pass.colorAttachments[i].texture) pass.colorAttachments[i].loadAction = MTLLoadActionLoad;
		if (pass.depthAttachment.texture) pass.depthAttachment.loadAction = MTLLoadActionLoad;
		if (pass.stencilAttachment.texture) pass.stencilAttachment.loadAction = MTLLoadActionLoad;
		if (const auto result = Lumen::MetalVulkan::BeginRenderEncoding(context,pass); result != VK_SUCCESS) return result;
		++context.physicalRenderEncoders;
		alias.written[0] = alias.written[1] = MTLColorWriteMaskNone;
	}
	alias.written[0] |= write[0];
	alias.written[1] |= write[1];
	return VK_SUCCESS;
}
