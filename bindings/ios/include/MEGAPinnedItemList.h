/**
 * @file MEGAPinnedItemList.h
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
#import <Foundation/Foundation.h>
#import "MEGAPinnedItem.h"

NS_ASSUME_NONNULL_BEGIN

/**
 * @brief List of MEGAPinnedItem objects
 *
 * Items are ordered by the position the user chose for them.
 */
@interface MEGAPinnedItemList : NSObject

/**
 * @brief The number of MEGAPinnedItem objects in the list
 */
@property (readonly, nonatomic) NSUInteger size;

/**
 * @brief The MEGAPinnedItem at the position index in the list
 *
 * If the index is negative or >= the size of the list, this function returns nil.
 *
 * @param index Position of the MEGAPinnedItem that we want to get from the list
 * @return MEGAPinnedItem at the position index in the list
 */
- (nullable MEGAPinnedItem *)pinnedItemAtIndex:(NSInteger)index;

@end

NS_ASSUME_NONNULL_END
