/**
 * @file NodeManagerTestBase.h
 * @brief Shared base fixture for unit tests that need nodes in the node manager.
 *
 * The node manager keeps its nodes in a DB table, so `NodeManagerTest` gives the client an
 * in-memory stub table. Tests add their own nodes with addNode().
 */

#pragma once

#include "DefaultedDbTable.h"
#include "utils.h"

#include <gtest/gtest.h>
#include <mega/megaapp.h>
#include <mega/megaclient.h>
#include <mega/nodemanager.h>

#include <memory>

namespace mt
{

class NodeManagerTest: public ::testing::Test
{
protected:
    void SetUp() override
    {
        auto* table = new DefaultedDbTable(mRng);
        client->sctable.reset(table);
        client->mNodeManager.setTable(table);
    }

    void TearDown() override
    {
        client.reset();
    }

    std::shared_ptr<mega::Node> addNode(const mega::nodetype_t type, const mega::handle h)
    {
        auto node = makeNode(*client, type, mega::NodeHandle().set6byte(h), nullptr);
        mega::NodeManager::MissingParentNodes missingParentNodes;
        client->mNodeManager.addNode(node, false, false, missingParentNodes);
        return node;
    }

    mega::PrnGen mRng;
    mega::MegaApp app;
    std::shared_ptr<mega::MegaClient> client = makeClient(app);
};

} // namespace mt
