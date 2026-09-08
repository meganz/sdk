/**
 * @file MEGAPinnedItemList.mm
 * @brief List of MEGAPinnedItem objects
 *
 * (c) 2026- by Mega Limited, Auckland, New Zealand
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

@property MegaPinnedItemList *pinnedItemList;
@property BOOL cMemoryOwn;

@end

@implementation MEGAPinnedItemList

- (instancetype)initWithMegaPinnedItemList:(MegaPinnedItemList *)megaPinnedItemList cMemoryOwn:(BOOL)cMemoryOwn {
    self = [super init];

    if (self != nil) {
        _pinnedItemList = megaPinnedItemList;
        _cMemoryOwn = cMemoryOwn;
    }

    return self;
}

- (void)dealloc {
    if (self.cMemoryOwn) {
        delete _pinnedItemList;
    }
}

- (MegaPinnedItemList *)getCPtr {
    return self.pinnedItemList;
}

- (MEGAPinnedItem *)pinnedItemAtIndex:(NSInteger)index {
    if (self.pinnedItemList == nil || index < 0 || (NSUInteger)index >= self.pinnedItemList->size()) {
        return nil;
    }

    const MegaPinnedItem *item = self.pinnedItemList->get((unsigned int)index);
    return item ? [[MEGAPinnedItem alloc] initWithMegaPinnedItem:item->copy() cMemoryOwn:YES] : nil;
}

- (NSUInteger)size {
    return self.pinnedItemList ? self.pinnedItemList->size() : 0;
}

@end
