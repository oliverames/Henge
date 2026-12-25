/* The Mac's screenshots (devices/pvg_mac.m, part of this test): the picture has the size of the texture it is taken from,
   whatever size the screen has when the GPU is done with it. Nothing is shown. */
#include "../devices/pvg_mac.m"

int main(void) {
    alarm(60);
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            puts("Mac screenshots: skipped, no Metal device here");
            return 0;
        }
        enum { W = 320, H = 240 };
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [device newTextureWithDescriptor:td];
        if (!tex) {
            puts("Mac screenshots: skipped, this device makes no shared textures");
            return 0;
        }
        NSString *name = [NSString stringWithFormat:@"henge-shot-%@", NSUUID.UUID.UUIDString];
        NSURL *dir = [[NSURL fileURLWithPath:NSTemporaryDirectory()] URLByAppendingPathComponent:name];
        if (![NSFileManager.defaultManager createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:NULL]) {
            fprintf(stderr, "FAIL no folder for the pictures\n");
            return 1;
        }
        NSURL *file = [dir URLByAppendingPathComponent:@"shot.png"];
        shot_path = strdup(file.fileSystemRepresentation);
        attach_time = [NSDate timeIntervalSinceReferenceDate];
        width = 1920, height = 1080; /* the screen's size now */
        save_png(tex);
        size_t w = 0, h = 0;
        CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)file, NULL);
        CGImageRef img = src ? CGImageSourceCreateImageAtIndex(src, 0, NULL) : NULL;
        if (img) w = CGImageGetWidth(img), h = CGImageGetHeight(img);
        CGImageRelease(img);
        if (src) CFRelease(src);
        [NSFileManager.defaultManager removeItemAtURL:dir error:NULL];
        if (w != W || h != H) {
            fprintf(stderr, "FAIL a %dx%d texture gave a %zux%zu picture\n", W, H, w, h);
            return 1;
        }
    }
    puts("Mac screenshots: ok");
    return 0;
}
