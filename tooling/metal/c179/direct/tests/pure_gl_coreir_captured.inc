// Included by tests/pure_gl_coreir.inc. Opt-in fidelity check of the GL path: the records Apple's renderer
// handed its own device on this Mac (PIANO_GL_CAPTURE_DIR, kept outside the repository) through the Direct
// device, compared with what Apple's pipelines answered there.
//
// index.txt, one line per item:
//   ir <n> <stage> <inputs bytes>
//   plugin <n> <base record> <kind> <bytes>
//   pipeline <n> <vertex record> <vertex plugin> <fragment record> <fragment plugin> <colour format>
//            args=vertex:<count> <name|type|index|active>... args=fragment:<count> ... layout=<buffer>:<stride>:<step>:<rate>...
//            attribute=<index>:<buffer>:<offset>:<format>...
// and return-NN-vertex.bin / return-NN-fragment.bin: the plugin return data of Apple's pipeline NN.

static NSData* glCapturedFile(NSString* directory, NSString* name)
{
    return [NSData dataWithContentsOfFile:[directory stringByAppendingPathComponent:name]];
}

static id<MTLFunction> glCapturedFunction(id<MTLDevice> device, NSString* directory, NSInteger record,
                                         NSInteger plugin, std::string& what)
{
    auto* ir = glCapturedFile(directory, [NSString stringWithFormat:@"ir-%02ld.bin", (long)record]);
    glRequire(ir != nil, std::string("GLCoreIR captured: missing record ") + std::to_string(record));
    // The stage comes from the record's line: "ir <n> <stage> <inputs bytes>".
    NSString* index = [[@" " stringByAppendingString:[NSString stringWithContentsOfFile:
        [directory stringByAppendingPathComponent:@"index.txt"] encoding:NSUTF8StringEncoding error:nil]]
        stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
    NSRange line = [index rangeOfString:[NSString stringWithFormat:@" ir %ld ", (long)record]];
    glRequire(line.location != NSNotFound, "GLCoreIR captured: record not in the index");
    NSArray<NSString*>* words = [[index substringFromIndex:line.location] componentsSeparatedByString:@" "];
    const MTLFunctionType stage = MTLFunctionType(words[3].integerValue); // "ir <n> <stage> <inputs bytes>"
    auto* inputs = glCapturedFile(directory, [NSString stringWithFormat:@"inputs-%02ld.bin", (long)record]);
    id<MTLFunction> function = glFunction(device, ir, inputs, stage);
    glRequire(function != nil, std::string("GLCoreIR captured: record ") + std::to_string(record) + " did not become a function");
    if (plugin) {
        auto* data = glCapturedFile(directory, [NSString stringWithFormat:@"plugin-%02ld.bin", (long)plugin]);
        glRequire(data != nil, "GLCoreIR captured: missing plugin data");
        function = ((id (*)(id, SEL, NSData*, NSUInteger))objc_msgSend)(
            function, sel_registerName("newFunctionWithPluginData:bitcodeType:"), data, NSUInteger(1));
        what = "variant of record " + std::to_string(record);
        glRequire(function != nil, std::string("GLCoreIR captured: the ") + what + " was refused");
        glRequire([function isKindOfClass:NAMDirectGLFunction.class] && function.functionType == stage,
                std::string("GLCoreIR captured: the ") + what + " is not a Direct function of its stage");
    }
    return function;
}

static void testGLCoreIRCaptured(id<MTLDevice> device)
{
    const char* path = std::getenv("PIANO_GL_CAPTURE_DIR");
    if (!path || !*path)
        return;
    NSString* directory = @(path);
    NSString* text = [NSString stringWithContentsOfFile:[directory stringByAppendingPathComponent:@"index.txt"]
                                               encoding:NSUTF8StringEncoding error:nil];
    glRequire(text.length > 0, "GLCoreIR captured: index.txt is unreadable");
    reset_failure_accounting_for_tests();
    gLogCapture.clear(500'000'000'000ULL);
    __block unsigned pipelines = 0, refused = 0, built = 0;
    [text enumerateLinesUsingBlock:^(NSString* line, BOOL* stop) {
        (void)stop;
        NSArray<NSString*>* words = [line componentsSeparatedByString:@" "];
        glRequire([words[0] isEqualToString:@"pipeline"] || [words[0] isEqualToString:@"ir"] ||
                    [words[0] isEqualToString:@"plugin"], "GLCoreIR captured: unknown index line");
        if (![words[0] isEqualToString:@"pipeline"])
            return;
        ++pipelines;
        std::string what;
        id<MTLFunction> vertex = glCapturedFunction(device, directory, words[2].integerValue, words[3].integerValue, what);
        id<MTLFunction> fragment = glCapturedFunction(device, directory, words[4].integerValue, words[5].integerValue, what);
        auto* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.label = @"com.apple.metal.gl";
        descriptor.vertexFunction = vertex;
        descriptor.fragmentFunction = fragment;
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormat(words[6].integerValue);
        NSString* stage = nil;
        NSMutableArray<NSArray<NSString*>*>* expected = [NSMutableArray array];
        for (NSString* word in words) {
            NSArray<NSString*>* pair = [word componentsSeparatedByString:@"="];
            if ([pair[0] isEqualToString:@"layout"]) {
                NSArray<NSString*>* fields = [pair[1] componentsSeparatedByString:@":"];
                descriptor.vertexDescriptor.layouts[fields[0].integerValue].stride = fields[1].integerValue;
                descriptor.vertexDescriptor.layouts[fields[0].integerValue].stepFunction = MTLVertexStepFunction(fields[2].integerValue);
                descriptor.vertexDescriptor.layouts[fields[0].integerValue].stepRate = fields[3].integerValue;
            } else if ([pair[0] isEqualToString:@"attribute"]) {
                NSArray<NSString*>* fields = [pair[1] componentsSeparatedByString:@":"];
                MTLVertexAttributeDescriptor* attribute = descriptor.vertexDescriptor.attributes[fields[0].integerValue];
                attribute.bufferIndex = fields[1].integerValue;
                attribute.offset = fields[2].integerValue;
                attribute.format = MTLVertexFormat(fields[3].integerValue);
            } else if ([pair[0] isEqualToString:@"args"]) {
                NSArray<NSString*>* head = [pair[1] componentsSeparatedByString:@":"];
                stage = head[0];
                [expected addObject:@[stage, head[1]]];
            } else if (stage) {
                [expected addObject:@[stage, word]];
            }
        }
        MTLRenderPipelineReflection* reflection = nil;
        NSError* error = nil;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:descriptor
            options:MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo reflection:&reflection error:&error];
        if (!state) {
            // A refusal here is the translator's (it names what it cannot lower), not the GL path's: report it.
            std::cout << "NOTE GLCoreIR captured pipeline " << pipelines << " was refused by the translator: "
                      << (error.localizedDescription.UTF8String ?: "") << "\n";
            ++refused;
            return;
        }
        ++built;
        // The plugin return data is the generator's, the same Apple's pipeline reported.
        for (NSString* which in @[@"vertex", @"fragment"]) {
            NSData* ours = ((id (*)(id, SEL))objc_msgSend)(reflection,
                sel_registerName([[which stringByAppendingString:@"PluginReturnData"] UTF8String]));
            NSData* apples = glCapturedFile(directory, [NSString stringWithFormat:@"return-%02d-%@.bin", pipelines, which]);
            glRequire(ours.length == apples.length && (!ours.length || !std::memcmp(ours.bytes, apples.bytes, ours.length)),
                    std::string("GLCoreIR captured: the ") + which.UTF8String + " plugin return data differs from Apple's");
            glRequire(ours.length == 0 || [[NSPropertyListSerialization propertyListWithData:ours options:0 format:NULL error:NULL]
                                          isKindOfClass:NSDictionary.class], "GLCoreIR captured: plugin return data is not a property list");
        }
        // Every argument Apple's shader reflection listed is reflected here with the same type and index. The
        // vertexBuffer.N entries are Apple's driver describing the vertex descriptor; they are counted, not compared.
        NSUInteger compared = 0, vertexBuffers = 0;
        NSString* current = nil;
        NSArray<MTLArgument*>* arguments = nil;
        for (NSArray<NSString*>* entry in expected) {
            if (entry.count == 2 && (entry[1].length == 0 || [entry[1] rangeOfCharacterFromSet:
                    [NSCharacterSet characterSetWithCharactersInString:@"|"]].location == NSNotFound)) {
                current = entry[0];
                arguments = [current isEqualToString:@"vertex"] ? reflection.vertexArguments : reflection.fragmentArguments;
                continue;
            }
            NSArray<NSString*>* fields = [entry[1] componentsSeparatedByString:@"|"];
            if (fields.count != 4)
                continue;
            if ([fields[0] hasPrefix:@"vertexBuffer."]) {
                ++vertexBuffers;
                continue;
            }
            MTLArgument* argument = glArgument(arguments, fields[0]);
            glRequire(argument != nil, std::string("GLCoreIR captured: Apple's argument ") + fields[0].UTF8String + " is not reflected");
            glRequire(argument.type == MTLArgumentType(fields[1].integerValue) && argument.index == fields[2].integerValue &&
                        argument.active == fields[3].boolValue,
                    std::string("GLCoreIR captured: argument ") + fields[0].UTF8String + " is reflected differently from Apple's");
            ++compared;
        }
        std::cout << "PASS GLCoreIR captured pipeline " << pipelines << ": " << compared << " argument(s) reflected as Apple's, "
                  << vertexBuffers << " vertex buffer entrie(s) of Apple's driver\n";
    }];
    glRequire(pipelines > 0 && built > 0, "GLCoreIR captured: no pipeline in the index");
    // A refusal of a record or of a variant is the GL path's own and a failure; a pipeline the translator
    // cannot lower (op=newRenderPipeline) is its refusal and reported above.
    for (const auto& event : gLogCapture.events)
        glRequire(event.message.find("op=newFunctionWithGLCoreIR") == std::string::npos &&
                      event.message.find("op=newFunctionWithPluginData") == std::string::npos,
                  "GLCoreIR captured: a captured record was refused: " + event.message);
    std::cout << "PASS GLCoreIR captured: " << built << " of Apple's " << pipelines
              << " GL pipelines built on the Direct device, " << refused << " refused by the translator\n";
}
