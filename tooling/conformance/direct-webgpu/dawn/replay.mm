// SPDX-License-Identifier: MIT
// replay TRACE ANSWERS: makes the WebGPU calls record.mjs wrote down on Dawn's Metal backend and saves what the workload
// reads back. Anything the trace holds that is not known here stops the run: a skipped call would be a false result.
#import <Foundation/Foundation.h>
#include <dawn/dawn_proc.h>
#include <dawn/native/DawnNative.h>
#include <dawn/webgpu_cpp.h>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace {
[[noreturn]] void stop(NSString *why) { fprintf(stderr, "replay: %s\n", why.UTF8String); exit(2); }

template <class T> T named(const std::map<std::string, T> &names, id name) {
    const auto found = names.find([name description].UTF8String);
    if (found == names.end()) stop([NSString stringWithFormat:@"unknown value %@", name]);
    return found->second;
}
using F = wgpu::TextureFormat;
const std::map<std::string, F> formats = {
    {"r8unorm", F::R8Unorm}, {"rg8unorm", F::RG8Unorm}, {"rgba8unorm", F::RGBA8Unorm}, {"bgra8unorm", F::BGRA8Unorm},
    {"rgba16uint", F::RGBA16Uint}, {"rgba32float", F::RGBA32Float}, {"stencil8", F::Stencil8}, {"depth16unorm", F::Depth16Unorm},
    {"depth24plus-stencil8", F::Depth24PlusStencil8}, {"bc1-rgba-unorm", F::BC1RGBAUnorm},
    {"bc3-rgba-unorm-srgb", F::BC3RGBAUnormSrgb}, {"bc4-r-snorm", F::BC4RSnorm}, {"bc5-rg-snorm", F::BC5RGSnorm},
    {"bc6h-rgb-ufloat", F::BC6HRGBUfloat}, {"bc6h-rgb-float", F::BC6HRGBFloat}};
const std::map<std::string, wgpu::TextureAspect> aspects = {{"all", wgpu::TextureAspect::All},
    {"depth-only", wgpu::TextureAspect::DepthOnly}, {"stencil-only", wgpu::TextureAspect::StencilOnly}};

struct Object {
    wgpu::Buffer buffer; wgpu::Texture texture; wgpu::TextureView view; wgpu::Sampler sampler; wgpu::ShaderModule module;
    wgpu::ComputePipeline compute; wgpu::RenderPipeline render; wgpu::BindGroupLayout layout; wgpu::BindGroup group;
    wgpu::CommandEncoder encoder; wgpu::CommandBuffer commands; wgpu::ComputePassEncoder computePass; wgpu::RenderPassEncoder renderPass;
    wgpu::RenderBundleEncoder bundleEncoder; wgpu::RenderBundle bundle;
};

struct Replay {
    std::deque<Object> objects;
    wgpu::Instance instance;
    wgpu::Device device;
    std::string lost;

    Object &at(id reference) {
        const NSUInteger index = [reference isKindOfClass:NSDictionary.class] ? [reference[@"$"] unsignedIntegerValue]
                                                                             : [reference unsignedIntegerValue];
        while (objects.size() <= index) objects.emplace_back();
        return objects[index];
    }
    static NSData *bytes(id value) { return [[NSData alloc] initWithBase64EncodedString:value[@"b"] options:0]; }
    static wgpu::Extent3D extent(NSArray *size) {
        return {[size[0] unsignedIntValue], size.count > 1 ? [size[1] unsignedIntValue] : 1, size.count > 2 ? [size[2] unsignedIntValue] : 1};
    }
    static wgpu::TexelCopyBufferLayout rows(NSDictionary *from) {
        wgpu::TexelCopyBufferLayout layout;
        layout.offset = [from[@"offset"] unsignedLongLongValue];
        if (from[@"bytesPerRow"]) layout.bytesPerRow = [from[@"bytesPerRow"] unsignedIntValue];
        if (from[@"rowsPerImage"]) layout.rowsPerImage = [from[@"rowsPerImage"] unsignedIntValue];
        return layout;
    }
    wgpu::TexelCopyBufferInfo buffer(NSDictionary *from) { return {.layout = rows(from), .buffer = at(from[@"buffer"]).buffer}; }
    wgpu::TexelCopyTextureInfo texture(NSDictionary *from) {
        wgpu::TexelCopyTextureInfo info;
        info.texture = at(from[@"texture"]).texture;
        info.mipLevel = [from[@"mipLevel"] unsignedIntValue];
        if (NSArray *origin = from[@"origin"])
            info.origin = {[origin[0] unsignedIntValue], [origin[1] unsignedIntValue], origin.count > 2 ? [origin[2] unsignedIntValue] : 0};
        info.aspect = from[@"aspect"] ? named(aspects, from[@"aspect"]) : wgpu::TextureAspect::All;
        return info;
    }
    void wait(wgpu::Future future) {
        if (instance.WaitAny(future, 120'000'000'000) != wgpu::WaitStatus::Success) stop(@"a wait did not end in two minutes");
    }

    wgpu::RenderPipeline renderPipeline(NSDictionary *from) {
        NSDictionary *vertex = from[@"vertex"], *fragment = from[@"fragment"];
        const std::string vertexName = [vertex[@"entryPoint"] UTF8String], fragmentName = [fragment[@"entryPoint"] UTF8String];
        std::deque<std::vector<wgpu::VertexAttribute>> attributes;
        std::vector<wgpu::VertexBufferLayout> buffers;
        for (NSDictionary *layout in vertex[@"buffers"]) {
            auto &list = attributes.emplace_back();
            for (NSDictionary *a in layout[@"attributes"]) {
                if (![a[@"format"] isEqual:@"float32x2"]) stop(@"unknown vertex format");
                list.push_back({.format = wgpu::VertexFormat::Float32x2, .offset = [a[@"offset"] unsignedLongLongValue],
                                .shaderLocation = [a[@"shaderLocation"] unsignedIntValue]});
            }
            buffers.push_back({.stepMode = wgpu::VertexStepMode::Vertex, .arrayStride = [layout[@"arrayStride"] unsignedLongLongValue],
                               .attributeCount = list.size(), .attributes = list.data()});
        }
        std::vector<wgpu::ColorTargetState> targets;
        for (NSDictionary *target in fragment[@"targets"]) targets.push_back({.format = named(formats, target[@"format"])});
        wgpu::FragmentState fragmentState{.module = at(fragment[@"module"]).module, .entryPoint = fragmentName.c_str(),
                                          .targetCount = targets.size(), .targets = targets.data()};
        wgpu::RenderPipelineDescriptor descriptor;
        descriptor.vertex = {.module = at(vertex[@"module"]).module, .entryPoint = vertexName.c_str(),
                             .bufferCount = buffers.size(), .buffers = buffers.data()};
        const bool strip = [from[@"primitive"][@"topology"] isEqual:@"triangle-strip"];
        descriptor.primitive.topology = strip ? wgpu::PrimitiveTopology::TriangleStrip : wgpu::PrimitiveTopology::TriangleList;
        if (from[@"multisample"]) descriptor.multisample.count = [from[@"multisample"][@"count"] unsignedIntValue];
        descriptor.fragment = &fragmentState;
        return device.CreateRenderPipeline(&descriptor);
    }
    wgpu::RenderPassEncoder renderPass(wgpu::CommandEncoder &encoder, NSDictionary *from) {
        std::vector<wgpu::RenderPassColorAttachment> colors;
        for (NSDictionary *a in from[@"colorAttachments"]) {
            wgpu::RenderPassColorAttachment color;
            color.view = at(a[@"view"]).view;
            if (a[@"resolveTarget"]) color.resolveTarget = at(a[@"resolveTarget"]).view;
            color.loadOp = [a[@"loadOp"] isEqual:@"load"] ? wgpu::LoadOp::Load : wgpu::LoadOp::Clear;
            color.storeOp = wgpu::StoreOp::Store;
            NSArray *clear = a[@"clearValue"];
            color.clearValue = {[clear[0] doubleValue], [clear[1] doubleValue], [clear[2] doubleValue], [clear[3] doubleValue]};
            colors.push_back(color);
        }
        wgpu::RenderPassDescriptor descriptor;
        descriptor.colorAttachmentCount = colors.size();
        descriptor.colorAttachments = colors.data();
        return encoder.BeginRenderPass(&descriptor);
    }
    wgpu::BindGroup bindGroup(NSDictionary *from) {
        std::vector<wgpu::BindGroupEntry> entries;
        for (NSDictionary *e in from[@"entries"]) {
            wgpu::BindGroupEntry entry;
            entry.binding = [e[@"binding"] unsignedIntValue];
            NSDictionary *resource = e[@"resource"];
            if (resource[@"buffer"]) entry.buffer = at(resource[@"buffer"]).buffer;
            else { entry.textureView = at(resource).view; entry.sampler = at(resource).sampler; }
            entries.push_back(entry);
        }
        wgpu::BindGroupDescriptor descriptor{.layout = at(from[@"layout"]).layout, .entryCount = entries.size(), .entries = entries.data()};
        return device.CreateBindGroup(&descriptor);
    }

    // The draws, common to a pass and a bundle.
    template <class E> bool draw(E &e, NSString *m, NSArray *a) {
        const auto number = [&](NSUInteger i, uint32_t other) { return a.count > i ? [a[i] unsignedIntValue] : other; };
        if ([m isEqual:@"setPipeline"]) e.SetPipeline(at(a[0]).render);
        else if ([m isEqual:@"setBindGroup"]) e.SetBindGroup([a[0] unsignedIntValue], at(a[1]).group);
        else if ([m isEqual:@"setVertexBuffer"]) e.SetVertexBuffer([a[0] unsignedIntValue], at(a[1]).buffer);
        else if ([m isEqual:@"setIndexBuffer"]) e.SetIndexBuffer(at(a[0]).buffer, wgpu::IndexFormat::Uint16);
        else if ([m isEqual:@"draw"]) e.Draw(number(0, 0), number(1, 1), number(2, 0), number(3, 0));
        else if ([m isEqual:@"drawIndirect"]) e.DrawIndirect(at(a[0]).buffer, [a[1] unsignedLongLongValue]);
        else if ([m isEqual:@"drawIndexedIndirect"]) e.DrawIndexedIndirect(at(a[0]).buffer, [a[1] unsignedLongLongValue]);
        else return false;
        return true;
    }

    // Makes one call; returns its answer, if the workload waits for one.
    NSDictionary *call(NSDictionary *line, size_t &scopes) {
        NSString *m = line[@"m"];
        NSArray *a = line[@"a"];
        Object &self = at(line[@"s"]);
        Object none, &result = line[@"r"] ? at(line[@"r"]) : none;
        NSDictionary *d = [a.firstObject isKindOfClass:NSDictionary.class] ? a[0] : nil;
        const auto is = [&](NSString *name) { return bool([m isEqual:name]); };
        wgpu::Queue queue = device.GetQueue();

        if (self.renderPass && draw(self.renderPass, m, a)) return nil;
        if (self.bundleEncoder && draw(self.bundleEncoder, m, a)) return nil;
        if (is(@"createBuffer")) {
            wgpu::BufferDescriptor b{.usage = wgpu::BufferUsage([d[@"usage"] unsignedLongLongValue]), .size = [d[@"size"] unsignedLongLongValue]};
            result.buffer = device.CreateBuffer(&b);
        } else if (is(@"createTexture")) {
            wgpu::TextureDescriptor t;
            t.usage = wgpu::TextureUsage([d[@"usage"] unsignedLongLongValue]);
            t.dimension = [d[@"dimension"] isEqual:@"3d"] ? wgpu::TextureDimension::e3D : wgpu::TextureDimension::e2D;
            t.size = extent(d[@"size"]);
            t.format = named(formats, d[@"format"]);
            if (d[@"mipLevelCount"]) t.mipLevelCount = [d[@"mipLevelCount"] unsignedIntValue];
            if (d[@"sampleCount"]) t.sampleCount = [d[@"sampleCount"] unsignedIntValue];
            result.texture = device.CreateTexture(&t);
        } else if (is(@"createView")) result.view = self.texture.CreateView();
        else if (is(@"createSampler")) result.sampler = device.CreateSampler();
        else if (is(@"createShaderModule")) {
            wgpu::ShaderSourceWGSL source;
            source.code = [d[@"code"] UTF8String];
            wgpu::ShaderModuleDescriptor s{.nextInChain = &source};
            result.module = device.CreateShaderModule(&s);
        } else if (is(@"createComputePipeline")) {
            const std::string name = [d[@"compute"][@"entryPoint"] UTF8String];
            wgpu::ComputePipelineDescriptor c;
            c.compute = {.module = at(d[@"compute"][@"module"]).module, .entryPoint = name.c_str()};
            result.compute = device.CreateComputePipeline(&c);
        } else if (is(@"createRenderPipeline")) result.render = renderPipeline(d);
        else if (is(@"getBindGroupLayout")) {
            const uint32_t group = [a[0] unsignedIntValue];
            result.layout = self.compute ? self.compute.GetBindGroupLayout(group) : self.render.GetBindGroupLayout(group);
        } else if (is(@"createBindGroup")) result.group = bindGroup(d);
        else if (is(@"createCommandEncoder")) result.encoder = device.CreateCommandEncoder();
        else if (is(@"createRenderBundleEncoder")) {
            std::vector<F> colors;
            for (id format in d[@"colorFormats"]) colors.push_back(named(formats, format));
            wgpu::RenderBundleEncoderDescriptor b{.colorFormatCount = colors.size(), .colorFormats = colors.data()};
            result.bundleEncoder = device.CreateRenderBundleEncoder(&b);
        } else if (is(@"finish")) {
            if (self.encoder) result.commands = self.encoder.Finish();
            else result.bundle = self.bundleEncoder.Finish();
        } else if (is(@"beginComputePass")) result.computePass = self.encoder.BeginComputePass();
        else if (is(@"beginRenderPass")) result.renderPass = renderPass(self.encoder, d);
        else if (is(@"executeBundles")) {
            std::vector<wgpu::RenderBundle> bundles;
            for (id bundle in a[0]) bundles.push_back(at(bundle).bundle);
            self.renderPass.ExecuteBundles(bundles.size(), bundles.data());
        } else if (is(@"end")) { if (self.renderPass) self.renderPass.End(); else self.computePass.End(); }
        else if (is(@"setPipeline")) self.computePass.SetPipeline(at(a[0]).compute);
        else if (is(@"setBindGroup")) self.computePass.SetBindGroup([a[0] unsignedIntValue], at(a[1]).group);
        else if (is(@"dispatchWorkgroups"))
            self.computePass.DispatchWorkgroups([a[0] unsignedIntValue], a.count > 1 ? [a[1] unsignedIntValue] : 1, a.count > 2 ? [a[2] unsignedIntValue] : 1);
        else if (is(@"dispatchWorkgroupsIndirect")) self.computePass.DispatchWorkgroupsIndirect(at(a[0]).buffer, [a[1] unsignedLongLongValue]);
        else if (is(@"clearBuffer")) self.encoder.ClearBuffer(at(a[0]).buffer);
        else if (is(@"copyBufferToBuffer"))
            self.encoder.CopyBufferToBuffer(at(a[0]).buffer, [a[1] unsignedLongLongValue], at(a[2]).buffer, [a[3] unsignedLongLongValue],
                                            [a[4] unsignedLongLongValue]);
        else if (is(@"copyBufferToTexture")) {
            const auto from = buffer(a[0]); const auto to = texture(a[1]); const auto size = extent(a[2]);
            self.encoder.CopyBufferToTexture(&from, &to, &size);
        } else if (is(@"copyTextureToBuffer")) {
            const auto from = texture(a[0]); const auto to = buffer(a[1]); const auto size = extent(a[2]);
            self.encoder.CopyTextureToBuffer(&from, &to, &size);
        } else if (is(@"copyTextureToTexture")) {
            const auto from = texture(a[0]), to = texture(a[1]); const auto size = extent(a[2]);
            self.encoder.CopyTextureToTexture(&from, &to, &size);
        } else if (is(@"writeBuffer")) {
            NSData *data = bytes(a[2]);
            queue.WriteBuffer(at(a[0]).buffer, [a[1] unsignedLongLongValue], data.bytes, data.length);
        } else if (is(@"writeTexture")) {
            NSData *data = bytes(a[1]);
            const auto to = texture(a[0]); const auto layout = rows(a[2]); const auto size = extent(a[3]);
            queue.WriteTexture(&to, data.bytes, data.length, &layout, &size);
        } else if (is(@"submit")) {
            std::vector<wgpu::CommandBuffer> commands;
            for (id c in a[0]) commands.push_back(at(c).commands);
            queue.Submit(commands.size(), commands.data());
        } else if (is(@"destroy")) { if (self.buffer) self.buffer.Destroy(); else self.texture.Destroy(); }
        else if (is(@"unmap")) self.buffer.Unmap();
        else if (is(@"mapAsync")) {
            std::string error;
            wait(self.buffer.MapAsync(wgpu::MapMode::Read, 0, wgpu::kWholeMapSize, wgpu::CallbackMode::WaitAnyOnly,
                                      [&](wgpu::MapAsyncStatus status, wgpu::StringView message) {
                                          if (status != wgpu::MapAsyncStatus::Success) error = "map: " + std::string(std::string_view(message));
                                      }));
            const void *data = error.empty() ? self.buffer.GetConstMappedRange() : nullptr;
            if (!data) return @{@"error": @(error.empty() ? "no mapped range" : error.c_str())};
            return @{@"bytes": [[NSData dataWithBytes:data length:self.buffer.GetSize()] base64EncodedStringWithOptions:0]};
        } else if (is(@"pushErrorScope")) {
            device.PushErrorScope([a[0] isEqual:@"validation"] ? wgpu::ErrorFilter::Validation : wgpu::ErrorFilter::OutOfMemory);
            ++scopes;
        } else if (is(@"popErrorScope")) {
            std::string error;
            wait(device.PopErrorScope(wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView message) {
                if (type != wgpu::ErrorType::NoError) error = std::string_view(message);
            }));
            --scopes;
            if (!error.empty()) return @{@"error": @(error.c_str())};
        } else stop([NSString stringWithFormat:@"unknown call %@", m]);
        return nil;
    }
};
}  // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 3) stop(@"usage: replay TRACE ANSWERS");
        NSData *text = [NSData dataWithContentsOfFile:@(argv[1])];
        NSDictionary *trace = text ? [NSJSONSerialization JSONObjectWithData:text options:0 error:nil] : nil;
        if (!trace) stop(@"no trace");
        dawnProcSetProcs(&dawn::native::GetProcs());

        Replay replay;
        const wgpu::InstanceFeatureName timed = wgpu::InstanceFeatureName::TimedWaitAny;
        wgpu::InstanceDescriptor instance{.requiredFeatureCount = 1, .requiredFeatures = &timed};
        replay.instance = wgpu::CreateInstance(&instance);
        wgpu::Adapter adapter;
        wgpu::RequestAdapterOptions options;
        options.backendType = wgpu::BackendType::Metal;
        replay.wait(replay.instance.RequestAdapter(&options, wgpu::CallbackMode::WaitAnyOnly,
            [&](wgpu::RequestAdapterStatus, wgpu::Adapter found, wgpu::StringView) { adapter = std::move(found); }));
        if (!adapter) stop(@"no Metal adapter");
        const std::vector<wgpu::FeatureName> features = {wgpu::FeatureName::TextureCompressionBC, wgpu::FeatureName::ShaderF16};
        for (const auto feature : features)
            if (!adapter.HasFeature(feature)) stop(@"the adapter lacks BC textures or f16");
        wgpu::DeviceDescriptor descriptor;
        descriptor.requiredFeatureCount = features.size();
        descriptor.requiredFeatures = features.data();
        descriptor.SetDeviceLostCallback(wgpu::CallbackMode::AllowSpontaneous,
            [](const wgpu::Device &, wgpu::DeviceLostReason reason, wgpu::StringView message, std::string *lost) {
                if (reason != wgpu::DeviceLostReason::Destroyed) *lost = std::string("lost: ") + std::string(std::string_view(message));
            }, &replay.lost);
        descriptor.SetUncapturedErrorCallback([](const wgpu::Device &, wgpu::ErrorType, wgpu::StringView message) {
            fprintf(stderr, "uncaptured: %.*s\n", int(message.length), message.data);
        });
        replay.wait(adapter.RequestDevice(&descriptor, wgpu::CallbackMode::WaitAnyOnly,
            [&](wgpu::RequestDeviceStatus, wgpu::Device found, wgpu::StringView) { replay.device = std::move(found); }));
        if (!replay.device) stop(@"no device");

        wgpu::AdapterInfo info;
        adapter.GetInfo(&info);
        const auto string = [](wgpu::StringView s) { return [[NSString alloc] initWithBytes:s.data length:s.length encoding:NSUTF8StringEncoding]; };
        NSMutableDictionary *answers = [@{@"adapter": @{@"vendor": string(info.vendor), @"architecture": string(info.architecture),
                                                        @"device": string(info.device), @"description": string(info.description)}} mutableCopy];
        NSMutableDictionary *of = [NSMutableDictionary dictionary];
        NSMutableArray *times = [NSMutableArray array];
        size_t scopes = 0, index = 0;
        for (NSDictionary *line in trace[@"calls"]) {
            @autoreleasepool {
                const size_t before = scopes;
                const double now = NSProcessInfo.processInfo.systemUptime * 1000;
                if (NSDictionary *answer = replay.call(line, scopes)) of[@(index).stringValue] = answer;
                if (!before && scopes) [times addObject:@(now)];
                if (before && !scopes) [times addObject:@(NSProcessInfo.processInfo.systemUptime * 1000)];
                ++index;
            }
        }
        answers[@"of"] = of;
        answers[@"scopes"] = times;
        if (!replay.lost.empty()) answers[@"lost"] = @(replay.lost.c_str());
        if (![[NSJSONSerialization dataWithJSONObject:answers options:0 error:nil] writeToFile:@(argv[2]) atomically:YES]) stop(@"cannot write");
        printf("%zu calls on %s%s\n", index, [answers[@"adapter"][@"device"] UTF8String], replay.lost.empty() ? "" : ", device lost");
        return replay.lost.empty() ? 0 : 1;
    }
}
