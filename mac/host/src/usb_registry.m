// SPDX-License-Identifier: GPL-2.0-or-later
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#include <sys/mount.h>

static id property(io_registry_entry_t entry, NSString *key) {
    return CFBridgingRelease(IORegistryEntryCreateCFProperty(entry, (__bridge CFStringRef)key, NULL, 0));
}

// Descendants include partition media and synthesized APFS volume media. Use
// the kernel mount table, so enumerating a drive never opens its filesystem.
static bool mediaState(io_service_t device, NSSet<NSString *> *mounts, bool *disk, bool *mounted) {
    io_iterator_t children = 0;
    if (IORegistryEntryCreateIterator(device, kIOServicePlane, kIORegistryIterateRecursively, &children)
        != KERN_SUCCESS) return false;
    io_service_t child;
    while ((child = IOIteratorNext(children))) {
        if (IOObjectConformsTo(child, "IOMedia")) {
            *disk = true;
            NSString *bsd = property(child, @"BSD Name");
            if (bsd) {
                for (NSString *source in mounts) {
                    // APFS snapshots can append another slice to the volume name.
                    if ([source isEqualToString:bsd] || [source hasPrefix:[bsd stringByAppendingString:@"s"]])
                        *mounted = true;
                }
            }
        }
        IOObjectRelease(child);
    }
    bool valid = IOIteratorIsValid(children);
    IOObjectRelease(children);
    return valid;
}

char *guesthouse_usb_registry_json(void) {
    @autoreleasepool {
        struct statfs *entries = NULL;
        int n = getmntinfo_r_np(&entries, MNT_NOWAIT);
        if (!n) return NULL;
        NSMutableSet *mounts = [NSMutableSet set];
        for (int i = 0; i < n; i++) {
            NSString *path = [NSString stringWithUTF8String:entries[i].f_mntfromname];
            if ([path hasPrefix:@"/dev/"]) [mounts addObject:[path substringFromIndex:5]];
        }
        free(entries);
        io_iterator_t devices = 0;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &devices)
            != KERN_SUCCESS) return NULL;
        NSMutableArray *result = [NSMutableArray array];
        bool valid = true;
        io_service_t device;
        while ((device = IOIteratorNext(devices))) {
            NSNumber *vendor = property(device, @"idVendor"), *product = property(device, @"idProduct");
            NSNumber *session = property(device, @"sessionID"), *location = property(device, @"locationID");
            id builtIn = property(device, @"Built-In");
            bool internal = [builtIn respondsToSelector:@selector(boolValue)] && [builtIn boolValue];
            if (vendor && product && location && session.unsignedLongLongValue &&
                [property(device, @"bDeviceClass") intValue] != 9 && !internal) {
                bool disk = false, mounted = false;
                valid &= mediaState(device, mounts, &disk, &mounted);
                [result addObject:@{
                    @"vendor_id": vendor, @"product_id": product, @"session": session, @"location": @(location.unsignedIntValue),
                    @"name": property(device, @"USB Product Name") ?: @"USB device",
                    @"manufacturer": property(device, @"USB Vendor Name") ?: NSNull.null,
                    @"serial": property(device, @"USB Serial Number") ?: NSNull.null,
                    @"disk": @(disk), @"mounted": @(mounted),
                }];
            }
            IOObjectRelease(device);
        }
        valid &= IOIteratorIsValid(devices);
        IOObjectRelease(devices);
        if (!valid) return NULL;
        NSData *data = [NSJSONSerialization dataWithJSONObject:result options:0 error:NULL];
        NSString *json = data ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : nil;
        return json ? strdup(json.UTF8String) : NULL;
    }
}
