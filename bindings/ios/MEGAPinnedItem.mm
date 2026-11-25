/**
 * @file MEGAPinnedItem.mm
 * @brief Represents a node pinned by the user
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
#import "MEGAPinnedItem.h"
#import "MEGANode+init.h"
#import "megaapi.h"

using namespace mega;

@interface MEGAPinnedItem ()

@property MegaPinnedItem *megaPinnedItem;
@property BOOL cMemoryOwn;

@end

@implementation MEGAPinnedItem

- (instancetype)initWithMegaPinnedItem:(MegaPinnedItem *)megaPinnedItem cMemoryOwn:(BOOL)cMemoryOwn {
    self = [super init];

    if (self != nil) {
        _megaPinnedItem = megaPinnedItem;
        _cMemoryOwn = cMemoryOwn;
    }

    return self;
}

- (void)dealloc {
    if (self.cMemoryOwn) {
        delete _megaPinnedItem;
    }
}

- (MegaPinnedItem *)getCPtr {
    return self.megaPinnedItem;
}

- (uint64_t)nodeHandle {
    return self.megaPinnedItem ? self.megaPinnedItem->getNodeHandle() : ::mega::INVALID_HANDLE;
}

- (int64_t)timestamp {
    return self.megaPinnedItem ? self.megaPinnedItem->getTimestamp() : 0;
}

- (NSInteger)position {
    return self.megaPinnedItem ? self.megaPinnedItem->getPosition() : 0;
}

- (BOOL)isAccessible {
    return self.megaPinnedItem ? self.megaPinnedItem->isAccessible() : NO;
}

- (MEGANode *)node {
    if (!self.megaPinnedItem) {
        return nil;
    }
    // getMegaNode() already returns a new copy that the caller owns.
    MegaNode *megaNode = self.megaPinnedItem->getMegaNode();
    return megaNode ? [[MEGANode alloc] initWithMegaNode:megaNode cMemoryOwn:YES] : nil;
}

@end
