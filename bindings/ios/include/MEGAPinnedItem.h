/**
 * @file MEGAPinnedItem.h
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
#import <Foundation/Foundation.h>
#import "MEGANode.h"

NS_ASSUME_NONNULL_BEGIN

/**
 * @brief Represents a node pinned by the user
 *
 * Pinned items are stored per account and shared by all its sessions.
 * Use [MEGASdk pinNodeWithHandle:delegate:], [MEGASdk unpinNodeWithHandle:delegate:],
 * [MEGASdk resetPinnedItemsWithOrderedHandles:delegate:] and [MEGASdk pinnedItemsWithDelegate:] to manage them.
 *
 * Objects of this class aren't live, they are snapshots taken when the object was created.
 */
@interface MEGAPinnedItem : NSObject

/**
 * @brief The handle of the pinned node
 *
 * This is the handle of the node MEGAPinnedItem.node returns.
 * When no such node is left in the account, this is the handle the record holds.
 * Pass it to [MEGASdk unpinNodeWithHandle:delegate:] to remove a record whose node is gone.
 */
@property (readonly, nonatomic) uint64_t nodeHandle;

/**
 * @brief When the node was pinned, in seconds since the epoch
 *
 * Zero when the stored record carried no readable timestamp.
 */
@property (readonly, nonatomic) int64_t timestamp;

/**
 * @brief The position of this item in the order chosen by the user, counting from 0
 */
@property (readonly, nonatomic) NSInteger position;

/**
 * @brief Whether the pinned node can still be reached
 *
 * NO when the node was removed, is in the rubbish bin, or the incoming share holding it was
 * revoked or no longer gives read access. NO does not mean MEGAPinnedItem.node is nil.
 */
@property (readonly, nonatomic, getter=isAccessible) BOOL accessible;

/**
 * @brief The pinned node
 *
 * A snapshot taken when the list was built. It is nil only when there is no such node left in the account.
 */
@property (readonly, nonatomic, nullable) MEGANode *node;

@end

NS_ASSUME_NONNULL_END
