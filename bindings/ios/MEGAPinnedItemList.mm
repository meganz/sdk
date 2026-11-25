/**
 * @file MEGAPinnedItemList.mm
 * @brief List of MEGAPinnedItem objects
 *
 * (c) 2026 by Mega Limited, Auckland, New Zealand
 *
 * This file is part of the MEGA SDK - Client Access Engine.
 *
 * Applications using the MEGA API must present a valid application key
 * and comply with the the rules set forth in the Terms of Service.
 *
 * The MEGA SDK is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * @copyright Simplified (2-clause) BSD License.
 *
 * You should have received a copy of the license along with this
 * program.
 */
#import "MEGAPinnedItemList.h"
#import "MEGAPinnedItem+init.h"

using namespace mega;

@interface MEGAPinnedItemList ()

@property MegaPinnedItemList *megaPinnedItemList;
@property BOOL cMemoryOwn;

@end

@implementation MEGAPinnedItemList

- (instancetype)initWithMegaPinnedItemList:(MegaPinnedItemList *)megaPinnedItemList cMemoryOwn:(BOOL)cMemoryOwn {
    self = [super init];

    if (self != nil) {
        _megaPinnedItemList = megaPinnedItemList;
        _cMemoryOwn = cMemoryOwn;
    }

    return self;
}

- (void)dealloc {
    if (self.cMemoryOwn) {
        delete _megaPinnedItemList;
    }
}

- (MegaPinnedItemList *)getCPtr {
    return self.megaPinnedItemList;
}

- (NSUInteger)size {
    return self.megaPinnedItemList ? self.megaPinnedItemList->size() : 0;
}

- (MEGAPinnedItem *)pinnedItemAtIndex:(NSInteger)index {
    if (!self.megaPinnedItemList || index < 0 || index >= (NSInteger)self.megaPinnedItemList->size()) {
        return nil;
    }
    const MegaPinnedItem *pinnedItem = self.megaPinnedItemList->get((unsigned int)index);
    return pinnedItem ? [[MEGAPinnedItem alloc] initWithMegaPinnedItem:pinnedItem->copy() cMemoryOwn:YES] : nil;
}

@end
