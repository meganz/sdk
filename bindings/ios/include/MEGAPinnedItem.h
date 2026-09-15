/**
 * @file MEGAPinnedItem.h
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
#import <Foundation/Foundation.h>
#import "MEGANode.h"

NS_ASSUME_NONNULL_BEGIN

/**
 * @brief One node the user pinned, as returned by [MEGASdk pinnedItems].
 *
 * Objects of this class aren't live, they are snapshots of the state in MEGA when the object is
 * created, they are immutable.
 */
@interface MEGAPinnedItem : NSObject

/**
 * @brief Handle of the pinned node.
 *
 * The handle of the node reported by node, so the two always name the same node. When an overwrite
 * has turned the pinned node into a previous file version, that is the current version of the file
 * rather than the node the item was pinned with.
 *
 * When no such node is left in the account, and node is therefore nil, this is the handle the
 * record holds. Pass it to [MEGASdk unpinNodeWithHandle:] to remove a record whose node is gone.
 */
@property (readonly, nonatomic) uint64_t nodeHandle;

/**
 * @brief When the node was pinned.
 */
@property (readonly, nonatomic, nullable) NSDate *timestamp;

/**
 * @brief Position of this item in the order the user chose, counted from 0.
 */
@property (readonly, nonatomic) NSUInteger position;

/**
 * @brief Whether the node behind this item can still be reached.
 *
 * NO once the node has been deleted, moved to the rubbish bin, or the incoming share holding it
 * has been revoked or no longer gives read access. Read-only shares remain accessible. The item is
 * kept either way: removing it is the user's decision, not the SDK's. This is not the same as node
 * being nil - see there.
 *
 * Evaluated when [MEGASdk pinnedItems] builds the list, so this object does not change afterwards.
 * Get a new list when MEGADelegate or MEGAGlobalDelegate reports a node update; an item can become
 * accessible again, for instance when the node is restored from the rubbish bin.
 */
@property (readonly, nonatomic, getter=isAccessible) BOOL accessible;

/**
 * @brief The pinned node, so that the app does not have to look it up.
 *
 * nil only when there is no such node left in the account: it was deleted for good, or the incoming
 * share holding it was revoked. A node that merely cannot be reached is still reported, with
 * accessible NO, so that the app can label an unavailable item.
 *
 * If an overwrite turns the pinned node into a previous file version, this follows the version
 * chain and returns the current version, which is the node nodeHandle names as well. Either handle
 * identifies the pinned file while the version chain remains in the account. The SDK also tries to
 * store the current handle, so that the record can survive the removal of the version it was made
 * with; that attempt is made in the background and can fail. Should two records end up naming one
 * file, they are reported as one item and merged into one record by the next write.
 *
 * It is a snapshot taken when the list was built and does not follow later changes to the node.
 */
@property (readonly, nonatomic, nullable) MEGANode *node;

@end

NS_ASSUME_NONNULL_END
