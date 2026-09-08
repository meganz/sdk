/**
 * @file MEGAPinnedItem.mm
 * @brief One node the user pinned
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

- (NSDate *)timestamp {
    return self.megaPinnedItem ? [[NSDate alloc] initWithTimeIntervalSince1970:self.megaPinnedItem->getTimestamp()] : nil;
}

- (NSUInteger)position {
    return self.megaPinnedItem ? (NSUInteger)self.megaPinnedItem->getPosition() : 0;
}

- (BOOL)isAccessible {
    return self.megaPinnedItem ? self.megaPinnedItem->isAccessible() : NO;
}

- (MEGANode *)node {
    if (!self.megaPinnedItem) {
        return nil;
    }

    // getMegaNode already hands over a copy, so take ownership of it as it is.
    MegaNode *node = self.megaPinnedItem->getMegaNode();
    return node ? [[MEGANode alloc] initWithMegaNode:node cMemoryOwn:YES] : nil;
}

@end
