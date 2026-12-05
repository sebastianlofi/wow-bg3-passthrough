// mslcheck FILE.metal...: compiles Metal shader source with the system's run-time compiler, as the render plugin does.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
int main(int argc, char** argv) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        int bad = 0;
        for (int i = 1; i < argc; i++) {
            NSError* err = nil;
            NSString* src = [NSString stringWithContentsOfFile:@(argv[i]) encoding:NSUTF8StringEncoding error:&err];
            id<MTLLibrary> lib = src ? [dev newLibraryWithSource:src options:nil error:&err] : nil;
            if (!lib) { bad = 1; printf("%s: FAILED\n%s\n", argv[i], err.localizedDescription.UTF8String); }
            else printf("%s: ok (%s)\n", argv[i], [[lib.functionNames componentsJoinedByString:@", "] UTF8String]);
        }
        return bad;
    }
}
