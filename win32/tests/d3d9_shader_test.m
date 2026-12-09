// Offline check of the D3D9 -> MSL shader translator: finds every D3D9 shader in a file (a game's shader package,
// or a dump directory's concatenation), translates it and compiles the result with Metal.
//
//   clang -fobjc-arc -O1 -I../runtime d3d9_shader_test.m ../runtime/d3d9_shader.c -framework Metal -framework Foundation -o d3d9_shader_test
//   ./d3d9_shader_test SHADERS.bin [--dump DIR] [--verbose]
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "d3d9_internal.h"

// the version token of a vs/ps 2.x or 3.x shader
static int is_shader_version(uint32_t token) {
    uint32_t kind = token >> 16;
    uint32_t major = (token >> 8) & 0xFF;
    uint32_t minor = token & 0xFF;
    return (kind == 0xFFFE || kind == 0xFFFF) && (major == 2 || major == 3) && (minor == 0 || minor == 1);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "usage: %s FILE [--dump DIR] [--verbose]\n", argv[0]);
            return 2;
        }
        const char *dump = NULL;
        int verbose = 0;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--dump") && i + 1 < argc)
                dump = argv[++i];
            else if (!strcmp(argv[i], "--verbose"))
                verbose = 1;
        }
        NSData *data = [NSData dataWithContentsOfFile:@(argv[1])];
        if (!data) {
            fprintf(stderr, "can't read %s\n", argv[1]);
            return 1;
        }
        const uint8_t *bytes = data.bytes;
        size_t size = data.length;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        int found = 0;
        int translated = 0;
        int compiled = 0;
        int duplicates = 0;
        NSMutableSet *hashes = [NSMutableSet set];
        NSMutableDictionary<NSString *, NSNumber *> *errors = [NSMutableDictionary dictionary];
        for (size_t offset = 0; offset + 8 <= size; offset++) {
            uint32_t version;
            memcpy(&version, bytes + offset, 4);
            if (!is_shader_version(version))
                continue;
            int pixel_shader = (version >> 16) == 0xFFFF;
            size_t tokens_left = (size - offset) / 4;
            uint32_t *tokens = malloc(tokens_left * 4 > (1u << 20) ? (1u << 20) : tokens_left * 4);
            size_t capacity = tokens_left > (1u << 18) ? (1u << 18) : tokens_left;
            memcpy(tokens, bytes + offset, capacity * 4);
            size_t length = d3d9_shader_length(tokens, capacity);
            if (!length) {
                free(tokens);
                continue;
            }
            found++;
            ShaderInfo info;
            if (!d3d9_translate_shader(tokens, length, &info)) {
                NSString *error = @(info.error);
                errors[error] = @(errors[error].intValue + 1);
                if (verbose)
                    printf("0x%zx %s: translate: %s\n", offset, pixel_shader ? "ps" : "vs", info.error);
                free(tokens);
                offset += length * 4 - 1;
                continue;
            }
            translated++;
            if ([hashes containsObject:@(info.hash)]) {
                duplicates++;
                free(info.msl);
                free(tokens);
                offset += length * 4 - 1;
                continue;
            }
            [hashes addObject:@(info.hash)];
            char *source = info.stage ? d3d9_ps_source(&info) : d3d9_vs_source(&info, NULL, NULL);
            NSError *compile_error = nil;
            MTLCompileOptions *options = [MTLCompileOptions new];
            id<MTLLibrary> library = [device newLibraryWithSource:@(source) options:options error:&compile_error];
            if (library && [library newFunctionWithName:info.stage ? @"ps_main" : @"vs_main"])
                compiled++;
            else {
                NSString *message = compile_error.localizedDescription ?: @"no function";
                // count each error by its first line
                NSRange error_start = [message rangeOfString:@"error: "];
                NSString *error =
                    error_start.location != NSNotFound ? [[message substringFromIndex:error_start.location]
                                                             componentsSeparatedByString:@"\n"][0] : message;
                errors[error] = @(errors[error].intValue + 1);
                if (verbose)
                    printf("0x%zx %s %08x: compile: %s\n", offset, info.stage ? "ps" : "vs", info.hash,
                           error.UTF8String);
                if (dump) {
                    NSString *path =
                        [NSString stringWithFormat:@"%s/%s_%08x.metal", dump, info.stage ? "ps" : "vs", info.hash];
                    [@(source) writeToFile:path atomically:NO encoding:NSUTF8StringEncoding error:nil];
                }
            }
            free(source);
            free(info.msl);
            free(tokens);
            offset += length * 4 - 1;
        }
        printf("shaders found %d, translated %d (%d duplicates), unique compiled %d of %lu\n", found, translated,
               duplicates, compiled, (unsigned long)hashes.count);
        NSArray *keys = [errors keysSortedByValueUsingSelector:@selector(compare:)];
        for (NSString *error in keys.reverseObjectEnumerator)
            printf("  %5d  %s\n", errors[error].intValue, error.UTF8String);
        return compiled == (int)hashes.count && errors.count == 0 ? 0 : 1;
    }
}
