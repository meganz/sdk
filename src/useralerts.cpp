/**
 * @file usernotifications.cpp
 * @brief additional megaclient code for user notifications
 *
 * (c) 2013-2018 by Mega Limited, Auckland, New Zealand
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

#include "mega.h"
#include "mega/megaclient.h"
#include "mega/useralerts.h"

#include <utility>

using std::to_string;
using std::make_pair;

namespace mega {

bool shouldDropStalePaymentReminder(MegaClient& mc, const UserAlert::PaymentReminder& reminder)
{
    if (!mc.mMyAccount.isProPlan())
    {
        return false;
    }

    const m_time_t timeLeft = mc.mMyAccount.getTimeLeft();
    if (timeLeft <= 0)
    {
        return false;
    }

    return reminder.expiryTime < m_time();
}

UserAlertRaw::UserAlertRaw()
    : t(0)
{
}

JSON UserAlertRaw::field(nameid nid) const
{
    map<nameid, string>::const_iterator i = fields.find(nid);
    JSON j;
    j.pos = i == fields.end() ? NULL : i->second.c_str();
    return j;
}

bool UserAlertRaw::has(nameid nid) const
{
    JSON j = field(nid);
    return j.pos != NULL;
}

int UserAlertRaw::getint(nameid nid, int default_value) const
{
    JSON j = field(nid);
    return j.pos && j.isnumeric() ? int(j.getint()) : default_value;
}

int64_t UserAlertRaw::getint64(nameid nid, int64_t default_value) const
{
    JSON j = field(nid);
    return j.pos && j.isnumeric() ? j.getint() : default_value;
}

handle UserAlertRaw::gethandle(nameid nid, int handlesize, handle default_value) const
{
    JSON j = field(nid);
    byte buf[9] = { 0 };
    return (j.pos && handlesize == Base64::atob(j.pos, buf, sizeof(buf))) ? MemAccess::get<handle>((const char*)buf) : default_value;
}

nameid UserAlertRaw::getnameid(nameid nid, nameid default_value) const
{
    JSON j = field(nid);
    nameid id = 0;
    while (*j.pos)
    {
        id = (id << 8) + static_cast<unsigned char>(*j.pos++);
    }

    return id ? id : default_value;
}

string UserAlertRaw::getstring(nameid nid, const char* default_value) const
{
    JSON j = field(nid);
    return j.pos ? j.pos : default_value;
}

bool UserAlertRaw::gethandletypearray(nameid nid, vector<handletype>& v) const
{
    JSON j = field(nid);
    if (j.pos && j.enterarray())
    {
        for (;;)
        {
            if (j.enterobject())
            {
                handletype ht;
                ht.h = UNDEF;
                ht.t = -1;
                for (bool reading = true; reading;)
                {
                    switch (j.getnameid())
                    {
                    case makeNameid("h"):
                        ht.h = j.gethandle(MegaClient::NODEHANDLE);
                        break;
                    case makeNameid("t"):
                        ht.t = int(j.getint());
                        break;
                    case EOO:
                        reading = false;
                        break;
                    default:
                        j.storeobject(NULL);
                    }
                }
                v.push_back(ht);
                j.leaveobject();
            }
            else
            {
                break;
            }
        }
        j.leavearray();
        return true;
    }
    return false;
}

bool UserAlertRaw::getstringarray(nameid nid, vector<string>& v) const
{
    JSON j = field(nid);
    if (j.pos && j.enterarray())
    {
        for (;;)
        {
            string s;
            if (j.storeobject(&s))
            {
                v.push_back(s);
            }
            else
            {
                break;
            }
        }
        j.leavearray();
    }
    return false;
}

UserAlertFlags::UserAlertFlags()
    : cloud_enabled(true)
    , contacts_enabled(true)
    , cloud_newfiles(true)
    , cloud_newshare(true)
    , cloud_delshare(true)
    , contacts_fcrin(true)
    , contacts_fcrdel(true)
    , contacts_fcracpt(true)
{
}

UserAlertPendingContact::UserAlertPendingContact()
    : u(0)
{
}



UserAlert::Base::Base(UserAlertRaw& un, unsigned int cid)
{
    id = cid;
    type = un.t;
    m_time_t timeDelta = un.getint64(makeNameid("td"), 0);
    pst.timestamp = m_time() - timeDelta;
    pst.userHandle = un.gethandle(name_id::u, MegaClient::USERHANDLE, UNDEF);
    pst.userEmail = un.getstring('m', "");

    tag = -1;
}

UserAlert::Base::Base(nameid t, handle uh, const string& email, m_time_t ts, unsigned int cid)
{
    id = cid;
    type = t;
    pst.userHandle = uh;
    pst.userEmail = email;
    pst.timestamp = ts;
    tag = -1;
}

UserAlert::Base::~Base()
{
}

void UserAlert::Base::updateEmail(MegaClient* mc)
{
    if (User* u = mc->finduser(user()))
    {
        pst.userEmail = u->email;
    }
}

bool UserAlert::Base::checkprovisional(handle , MegaClient*)
{
    return true;
}

void UserAlert::Base::text(string& header, string& title, MegaClient* mc)
{
    // should be overridden
    updateEmail(mc);
    ostringstream s;
    s << "notification: type " << type << " time " << ts() << " user " << user() << " seen " << seen();
    title =  s.str();
    header = email();
}

bool UserAlert::Base::serialize(string* d) const
{
    CacheableWriter w(*d);
    w.serializecompressedu64(type); // this will be unserialized in UserAlerts::unserializeAlert()
    w.serializecompressedi64(ts());
    w.serializehandle(user());
    w.serializestring(email());
    w.serializebool(relevant());
    w.serializebool(seen());

    return true;
}

unique_ptr<UserAlert::Base::Persistent> UserAlert::Base::readBase(CacheableReader& r)
{
    auto p = std::make_unique<Persistent>();
    if (r.unserializecompressedi64(p->timestamp)
        && r.unserializehandle(p->userHandle)
        && r.unserializestring(p->userEmail)
        && r.unserializebool(p->relevant)
        && r.unserializebool(p->seen))
    {
        return p;
    }

    return nullptr;
}

unique_ptr<UserAlert::Base::Persistent> UserAlert::Base::unserialize(std::string* d)
{
    CacheableReader r(*d);
    if (auto p = readBase(r))
    {
        r.eraseused(*d);
        return p;
    }

    return nullptr;
}

UserAlert::IncomingPendingContact::IncomingPendingContact(UserAlertRaw& un, unsigned int id)
    : Base(un, id)
{
    mPcrHandle = un.gethandle('p', MegaClient::PCRHANDLE, UNDEF);
    pst.userHandle = mPcrHandle;    // for backwards compatibility, due to legacy bug

    m_time_t dts = un.getint64(makeNameid("dts"), 0);
    m_time_t rts = un.getint64(makeNameid("rts"), 0);
    initTs(dts, rts);
}

UserAlert::IncomingPendingContact::IncomingPendingContact(m_time_t dts,
                                                          m_time_t rts,
                                                          handle p,
                                                          const string& email,
                                                          m_time_t timestamp,
                                                          unsigned int id):
    Base(name_id::ipc, p, email, timestamp, id)
    // passing PCR's handle as the user's handle for backwards compatibility, due to legacy bug
{
    mPcrHandle = p;

    initTs(dts, rts);
}

void UserAlert::IncomingPendingContact::initTs(m_time_t dts, m_time_t rts)
{
    requestWasDeleted = dts != 0;
    requestWasReminded = rts != 0;

    if (requestWasDeleted)       pst.timestamp = dts;
    else if (requestWasReminded) pst.timestamp = rts;
}

void UserAlert::IncomingPendingContact::text(string& header, string& title, MegaClient* mc)
{
    updateEmail(mc);
    if (requestWasDeleted)
    {
        title = "Cancelled their contact request"; // 7151
    }
    else if (requestWasReminded)
    {
        title = "Reminder: You have a contact request"; // 7150
    }
    else
    {
        title = "Sent you a contact request"; // 5851
    }
    header = email();
}

bool UserAlert::IncomingPendingContact::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializehandle(mPcrHandle);
    w.serializebool(requestWasDeleted);
    w.serializebool(requestWasReminded);
    w.serializeexpansionflags();

    return true;
}

UserAlert::IncomingPendingContact* UserAlert::IncomingPendingContact::unserialize(string* d, unsigned id)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    handle pcrHandle = 0;
    bool deleted = false;
    bool reminded = false;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializehandle(pcrHandle) &&
        r.unserializebool(deleted) &&
        r.unserializebool(reminded) &&
        r.unserializeexpansionflags(expF, 0))
    {
        auto* ipc = new IncomingPendingContact(0, 0, p->userHandle, p->userEmail, p->timestamp, id);
        ipc->mPcrHandle = pcrHandle;
        ipc->requestWasDeleted = deleted;
        ipc->requestWasReminded = reminded;
        ipc->setRelevant(p->relevant);
        ipc->setSeen(p->seen);
        return ipc;
    }

    return nullptr;
}

UserAlert::ContactChange::ContactChange(UserAlertRaw& un, unsigned int id)
    : Base(un, id)
{
    action = un.getint(name_id::c, -1);
    pst.relevant = action >= 0 && action < 4;
    assert(action >= 0 && action < 4);
}

UserAlert::ContactChange::ContactChange(int c,
                                        handle uh,
                                        const string& email,
                                        m_time_t timestamp,
                                        unsigned int id):
    Base(name_id::c, uh, email, timestamp, id)
{
    action = c;
    assert(action >= 0 && action < 4);
}

bool UserAlert::ContactChange::checkprovisional(handle ou, MegaClient* mc)
{
    return ou != mc->me;
}

void UserAlert::ContactChange::text(string& header, string& title, MegaClient* mc)
{
    updateEmail(mc);

    if (action == 0)
    {
        title = "Deleted you as a contact"; // 7146
    }
    else if (action == 1)
    {
        title = "Contact relationship established"; // 7145
    }
    else if (action == 2)
    {
        title = "Account has been deleted/deactivated"; // 7144
    }
    else if (action == 3)
    {
        title = "Blocked you as a contact"; //7143
    }
    header = email();
}

bool UserAlert::ContactChange::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializei32(action);
    w.serializeexpansionflags();

    return true;
}

UserAlert::ContactChange* UserAlert::ContactChange::unserialize(string* d, unsigned id)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    int act = 0;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializeu32(reinterpret_cast<unsigned&>(act)) &&
        r.unserializeexpansionflags(expF, 0))
    {
        auto* cc = new ContactChange(act, p->userHandle, p->userEmail, p->timestamp, id);
        cc->setRelevant(p->relevant);
        cc->setSeen(p->seen);
        return cc;
    }

    return nullptr;
}

UserAlert::UpdatedPendingContactIncoming::UpdatedPendingContactIncoming(UserAlertRaw& un, unsigned int id)
    : Base(un, id)
{
    action = un.getint('s', -1);
    pst.relevant = action >= 1 && action < 4;
}

UserAlert::UpdatedPendingContactIncoming::UpdatedPendingContactIncoming(int s,
                                                                        handle uh,
                                                                        const string& email,
                                                                        m_time_t timestamp,
                                                                        unsigned int id):
    Base(name_id::upci, uh, email, timestamp, id),
    action(s)
{}

void UserAlert::UpdatedPendingContactIncoming::text(string& header, string& title, MegaClient* mc)
{
    updateEmail(mc);
    if (action == 1)
    {
        title = "You ignored a contact request"; // 7149
    }
    else if (action == 2)
    {
        title = "You accepted a contact request"; // 7148
    }
    else if (action == 3)
    {
        title = "You denied a contact request"; // 7147
    }
    header = email();
}

bool UserAlert::UpdatedPendingContactIncoming::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializei32(action);
    w.serializeexpansionflags();

    return true;
}

UserAlert::UpdatedPendingContactIncoming* UserAlert::UpdatedPendingContactIncoming::unserialize(string* d, unsigned id)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    int act = 0;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializeu32(reinterpret_cast<unsigned&>(act)) &&
        r.unserializeexpansionflags(expF, 0))
    {
        auto* upci = new UpdatedPendingContactIncoming(act, p->userHandle, p->userEmail, p->timestamp, id);
        upci->setRelevant(p->relevant);
        upci->setSeen(p->seen);
        return upci;
    }

    return nullptr;
}

UserAlert::UpdatedPendingContactOutgoing::UpdatedPendingContactOutgoing(UserAlertRaw& un, unsigned int id)
    : Base(un, id)
{
    action = un.getint('s', -1);
    pst.relevant = action == 2 || action == 3;
}

UserAlert::UpdatedPendingContactOutgoing::UpdatedPendingContactOutgoing(int s,
                                                                        handle uh,
                                                                        const string& email,
                                                                        m_time_t timestamp,
                                                                        unsigned int id):
    Base(name_id::upco, uh, email, timestamp, id),
    action(s)
{}

void UserAlert::UpdatedPendingContactOutgoing::text(string& header, string& title, MegaClient* mc)
{
    updateEmail(mc);
    if (action == 2)
    {
        title = "Accepted your contact request"; // 5852
    }
    else if (action == 3)
    {
        title = "Denied your contact request"; // 5853
    }
    header = email();
}

bool UserAlert::UpdatedPendingContactOutgoing::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializei32(action);
    w.serializeexpansionflags();

    return true;
}

UserAlert::UpdatedPendingContactOutgoing* UserAlert::UpdatedPendingContactOutgoing::unserialize(string* d, unsigned id)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    int act = 0;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializeu32(reinterpret_cast<unsigned&>(act)) &&
        r.unserializeexpansionflags(expF, 0))
    {
        auto* upco = new UpdatedPendingContactOutgoing(act, p->userHandle, p->userEmail, p->timestamp, id);
        upco->setRelevant(p->relevant);
        upco->setSeen(p->seen);
        return upco;
    }

    return nullptr;
}

UserAlert::NewShare::NewShare(UserAlertRaw& un, unsigned int id)
    : Base(un, id)
{
    folderhandle = un.gethandle('n', MegaClient::NODEHANDLE, UNDEF);
}

UserAlert::NewShare::NewShare(handle h,
                              handle uh,
                              const string& email,
                              m_time_t timestamp,
                              unsigned int id):
    Base(name_id::share, uh, email, timestamp, id)
{
    folderhandle = h;
}

void UserAlert::NewShare::text(string& header, string& title, MegaClient* mc)
{
    updateEmail(mc);
    if (!email().empty())
    {
        title =  "New shared folder from " + email(); // 824
    }
    else
    {
        title = "New shared folder"; // 825
    }
    header = email();
}

bool UserAlert::NewShare::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializehandle(folderhandle);
    w.serializeexpansionflags();

    return true;
}

UserAlert::NewShare* UserAlert::NewShare::unserialize(string* d, unsigned id)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    handle h = 0;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializehandle(h) &&
        r.unserializeexpansionflags(expF, 0))
    {
        auto* ns = new NewShare(h, p->userHandle, p->userEmail, p->timestamp, id);
        ns->setRelevant(p->relevant);
        ns->setSeen(p->seen);
        return ns;
    }

    return nullptr;
}

UserAlert::DeletedShare::DeletedShare(UserAlertRaw& un, unsigned int id)
    : Base(un, id)
{
    ownerHandle = un.gethandle('o', MegaClient::USERHANDLE, UNDEF);
    folderHandle = un.gethandle('n', MegaClient::NODEHANDLE, UNDEF);
}

UserAlert::DeletedShare::DeletedShare(handle uh,
                                      const string& email,
                                      handle ownerhandle,
                                      handle folderhandle,
                                      m_time_t ts,
                                      unsigned int id):
    Base(name_id::dshare, uh, email, ts, id)
{
    ownerHandle = ownerhandle;
    folderHandle = folderhandle;
}

void UserAlert::DeletedShare::updateEmail(MegaClient* mc)
{
    Base::updateEmail(mc);

    if (std::shared_ptr<Node> n = mc->nodebyhandle(folderHandle))
    {
        folderPath = n->displaypath();
        folderName = n->displayname();
    }
}

void UserAlert::DeletedShare::text(string& header, string& title, MegaClient* mc)
{
    updateEmail(mc);
    ostringstream s;

    if (user() == ownerHandle)
    {
        if (!email().empty())
        {
            s << "Access to folders shared by " << email() << " was removed"; // 7879
        }
        else
        {
            s << "Access to folders was removed"; // 7880
        }
    }
    else
    {
       if (!email().empty())
       {
           s << "User " << email() << " has left the shared folder " << folderName;  //19153
       }
       else
       {
           s << "A user has left the shared folder " << folderName;  //19154
       }
    }
    title = s.str();
    header = email();
}

bool UserAlert::DeletedShare::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializehandle(folderHandle);
    w.serializestring(folderPath);
    w.serializestring(folderName);
    w.serializehandle(ownerHandle);
    w.serializeexpansionflags();

    return true;
}

UserAlert::DeletedShare* UserAlert::DeletedShare::unserialize(string* d, unsigned id)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    handle h = 0;
    string fp, fn;
    handle o = 0;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializehandle(h) &&
        r.unserializestring(fp) &&
        r.unserializestring(fn) &&
        r.unserializehandle(o) &&
        r.unserializeexpansionflags(expF, 0))
    {
        auto* ds = new DeletedShare(p->userHandle, p->userEmail, o, h, p->timestamp, id);
        ds->folderPath = fp;
        ds->folderName = fn;
        ds->setRelevant(p->relevant);
        ds->setSeen(p->seen);
        return ds;
    }

    return nullptr;
}

UserAlert::NewSharedNodes::NewSharedNodes(UserAlertRaw& un, unsigned int id)
    : Base(un, id)
{

    vector<UserAlertRaw::handletype> f;
    un.gethandletypearray('f', f);
    parentHandle = un.gethandle('n', MegaClient::NODEHANDLE, UNDEF);

    for (size_t n = f.size(); n--; )
    {
        if (f[n].t == FOLDERNODE)
        {
            folderNodeHandles.push_back(f[n].h);
        }
        else if (f[n].t == FILENODE)
        {
            fileNodeHandles.push_back(f[n].h);
        }
        // else should not be happening, we can add a sanity check
    }
}

UserAlert::NewSharedNodes::NewSharedNodes(handle uh,
                                          handle ph,
                                          m_time_t timestamp,
                                          unsigned int id,
                                          vector<handle>&& fileHandles,
                                          vector<handle>&& folderHandles):
    Base(name_id::put, uh, string(), timestamp, id),
    parentHandle(ph),
    fileNodeHandles(std::move(fileHandles)),
    folderNodeHandles(std::move(folderHandles))
{
    assert(!ISUNDEF(uh));
}

// Get wording for the number of files and folders added
static string nodeCountText(size_t folderCount, size_t fileCount)
{
    ostringstream notificationText;
    if ((folderCount > 1) && (fileCount > 1))
    {
        notificationText << folderCount << " folders and " << fileCount << " files";
    }
    else if ((folderCount > 1) && (fileCount == 1))
    {
        notificationText << folderCount << " folders and 1 file";
    }
    else if ((folderCount == 1) && (fileCount > 1))
    {
        notificationText << "1 folder and " << fileCount << " files";
    }
    else if ((folderCount == 1) && (fileCount == 1))
    {
        notificationText << "1 folder and 1 file";
    }
    else if (folderCount > 1)
    {
        notificationText << folderCount << " folders";
    }
    else if (fileCount > 1)
    {
        notificationText << fileCount << " files";
    }
    else if (folderCount == 1)
    {
        notificationText << "1 folder";
    }
    else if (fileCount == 1)
    {
        notificationText << "1 file";
    }
    else
    {
        notificationText << "nothing";
    }
    return notificationText.str();
}

void UserAlert::NewSharedNodes::text(string& header, string& title, MegaClient* mc)
{
    updateEmail(mc);

    const auto folderCount = folderNodeHandles.size();
    const auto fileCount = fileNodeHandles.size();
    const string notificationText = nodeCountText(folderCount, fileCount);

    // Set wording of the title
    if (!email().empty())
    {
        title = email() + " added " + notificationText;
    }
    else if ((fileCount + folderCount) > 1)
    {
        title = notificationText + " have been added";
    }
    else
    {
        title = notificationText + " has been added";
    }
    header = email();
}

static void serializeHandles(CacheableWriter& w, const vector<handle>& handles)
{
    w.serializecompressedu64(handles.size());
    for (handle h: handles)
    {
        w.serializehandle(h);
    }
}

bool UserAlert::NewSharedNodes::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializehandle(parentHandle);
    serializeHandles(w, fileNodeHandles);
    serializeHandles(w, folderNodeHandles);
    w.serializeexpansionflags();
    return true;
}

static bool unserializeHandles(CacheableReader& r, vector<handle>& handles)
{
    uint64_t n = 0;
    if (!r.unserializecompressedu64(n))
    {
        return false;
    }

    // The count comes from the cache, so a damaged record must not make a huge allocation
    if (n > static_cast<uint64_t>(r.end - r.ptr) / sizeof(handle))
    {
        return false;
    }

    handles.assign(static_cast<size_t>(n), UNDEF);
    for (auto& h: handles)
    {
        if (!r.unserializehandle(h))
        {
            return false;
        }
    }
    return true;
}

UserAlert::NewSharedNodes* UserAlert::NewSharedNodes::unserialize(string* d, unsigned id)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    handle ph = 0;
    vector<handle> fileHandles;
    vector<handle> folderHandles;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializehandle(ph) && unserializeHandles(r, fileHandles) &&
        unserializeHandles(r, folderHandles) && r.unserializeexpansionflags(expF, 0))
    {
        auto* nsn = new NewSharedNodes(p->userHandle,
                                       ph,
                                       p->timestamp,
                                       id,
                                       std::move(fileHandles),
                                       std::move(folderHandles));
        nsn->setRelevant(p->relevant);
        nsn->setSeen(p->seen);
        return nsn;
    }

    return nullptr;
}

UserAlert::RemovedSharedNode::RemovedSharedNode(UserAlertRaw& un, unsigned int id)
    : Base(un, id)
{
    vector<UserAlertRaw::handletype> handlesAndNodeTypes;
    un.gethandletypearray('f', handlesAndNodeTypes);

    for (const auto& handleAndType: handlesAndNodeTypes)
    {
        nodeHandles.push_back(handleAndType.h);
    }
}

UserAlert::RemovedSharedNode::RemovedSharedNode(handle uh,
                                                m_time_t timestamp,
                                                unsigned int id,
                                                vector<handle>&& handles):
    Base(name_id::d, uh, string(), timestamp, id),
    nodeHandles(std::move(handles))
{}

void UserAlert::RemovedSharedNode::text(string& header, string& title, MegaClient* mc)
{
    updateEmail(mc);
    ostringstream s;
    const auto itemsNumber = nodeHandles.size();
    if (itemsNumber > 1)
    {
        s << "Removed " << itemsNumber << " items from a share"; // 8913
    }
    else
    {
        s << "Removed item from shared folder"; // 8910
    }
    title = s.str();
    header = email();
}

bool UserAlert::RemovedSharedNode::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);

    w.serializecompressedu64(nodeHandles.size());
    for (auto& h : nodeHandles)
    {
        w.serializehandle(h);
    }

    w.serializeexpansionflags();
    return true;
}

UserAlert::RemovedSharedNode* UserAlert::RemovedSharedNode::unserialize(string* d, unsigned id)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    uint64_t n = 0;

    CacheableReader r(*d);
    if (r.unserializecompressedu64(n))
    {
        vector<handle> vh(static_cast<size_t>(n), 0);
        if (n)
        {
            for (auto& h : vh)
            {
                if (!r.unserializehandle(h))
                {
                    break;
                }
            }
        }

        unsigned char expF[8];
        if (!r.unserializeexpansionflags(expF, 0))
        {
            return nullptr;
        }

        auto* rsn = new RemovedSharedNode(p->userHandle, p->timestamp, id, std::move(vh));
        rsn->setRelevant(p->relevant);
        rsn->setSeen(p->seen);
        return rsn;
    }

    return nullptr;
}

UserAlert::UpdatedSharedNode::UpdatedSharedNode(UserAlertRaw& un, unsigned int id)
    : Base(un, id)
{
    vector<UserAlertRaw::handletype> handlesAndNodeTypes;
    un.gethandletypearray('f', handlesAndNodeTypes);

    for (const auto& handleAndType: handlesAndNodeTypes)
    {
        nodeHandles.push_back(handleAndType.h);
    }
}

UserAlert::UpdatedSharedNode::UpdatedSharedNode(handle uh,
                                                m_time_t timestamp,
                                                unsigned int id,
                                                vector<handle>&& handles):
    Base(name_id::u, uh, string(), timestamp, id),
    nodeHandles(std::move(handles))
{}

void UserAlert::UpdatedSharedNode::text(string& header, string& title, MegaClient* mc)
{
    updateEmail(mc);
    header = email();
    const auto itemsNumber = nodeHandles.size();
    const string& itemText = (itemsNumber == 1) ? "" : "s";
    title = "Updated " + to_string(itemsNumber) + " item" + itemText + " in shared folder";
}

bool UserAlert::UpdatedSharedNode::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);

    w.serializecompressedu64(nodeHandles.size());
    for (auto& h : nodeHandles)
    {
        w.serializehandle(h);
    }

    w.serializeexpansionflags();
    return true;
}

UserAlert::UpdatedSharedNode* UserAlert::UpdatedSharedNode::unserialize(string* d, unsigned id)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    uint64_t n = 0;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializecompressedu64(n))
    {
        vector<handle> vh(static_cast<size_t>(n), 0);
        if (n)
        {
            for (auto& h : vh)
            {
                if (!r.unserializehandle(h))
                {
                    break;
                }
            }
        }

        if (!r.unserializeexpansionflags(expF, 0))
        {
            return nullptr;
        }

        auto* usn = new UpdatedSharedNode(p->userHandle, p->timestamp, id, std::move(vh));
        usn->setRelevant(p->relevant);
        usn->setSeen(p->seen);
        return usn;
    }

    return nullptr;
}

string UserAlert::Payment::getProPlanName()
{
    switch (planNumber) {
    case ACCOUNT_TYPE_PROI:
        return "Pro I"; // 5819
    case ACCOUNT_TYPE_PROII:
        return "Pro II"; // 6125
    case ACCOUNT_TYPE_PROIII:
        return "Pro III"; // 6126
    case ACCOUNT_TYPE_LITE:
        return "Pro Lite"; // 8413
    case ACCOUNT_TYPE_BUSINESS:
        return "Business";  // 19530
    case ACCOUNT_TYPE_PRO_FLEXI:
        return "Pro Flexi";
    case ACCOUNT_TYPE_STARTER:
        return "Starter";
    case ACCOUNT_TYPE_BASIC:
        return "Basic";
    case ACCOUNT_TYPE_ESSENTIAL:
        return "Essential";
    case ACCOUNT_TYPE_FREE:
        [[fallthrough]];
    default:
        return "Free"; // 435
    }
}

UserAlert::Payment::Payment(UserAlertRaw& un, unsigned int id)
    : Base(un, id)
{
    success = 's' == un.getnameid('r', 0);
    planNumber = un.getint('p', 0);
}

UserAlert::Payment::Payment(bool s, int plan, m_time_t timestamp, unsigned int id, nameid paymentType)
    : Base(paymentType, UNDEF, "", timestamp, id)
{
    success = s;
    planNumber = plan;
}

void UserAlert::Payment::text(string& header, string& title, MegaClient* mc)
{
    updateEmail(mc);
    ostringstream s;
    if (success)
    {
        s << "Your payment for the " << getProPlanName() << " plan was received."; // 7142
    }
    else
    {
        s << "Your payment for the " << getProPlanName() << " plan was unsuccessful."; // 7141
    }
    title = s.str();
    header = "Payment info"; // 1230
}

bool UserAlert::Payment::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializebool(success);
    w.serializei32(planNumber);
    w.serializeexpansionflags();

    return true;
}

UserAlert::Payment* UserAlert::Payment::unserialize(string* d, unsigned id, nameid paymentType)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    bool s = false;
    int plan = 0;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializebool(s) &&
        r.unserializeu32(reinterpret_cast<unsigned&>(plan)) &&
        r.unserializeexpansionflags(expF, 0))
    {
        auto* pmt = new Payment(s, plan, p->timestamp, id, paymentType);
        pmt->setRelevant(p->relevant);
        pmt->setSeen(p->seen);
        return pmt;
    }

    return nullptr;
}

UserAlert::PaymentReminder::PaymentReminder(UserAlertRaw& un, unsigned int id)
    : Base(un, id)
{
    expiryTime = un.getint64(makeNameid("ts"), ts());
}

UserAlert::PaymentReminder::PaymentReminder(m_time_t expiryts, unsigned int id):
    Base(name_id::pses, UNDEF, "", m_time(), id)
{
    expiryTime = expiryts;
}

UserAlert::PaymentReminder::PaymentReminder(m_time_t creation, m_time_t expiry, unsigned int id):
    Base(name_id::pses, UNDEF, "", creation, id)
{
    expiryTime = expiry;
}

void UserAlert::PaymentReminder::text(string& header, string& title, MegaClient* mc)
{
    updateEmail(mc);
    m_time_t now = m_time();
    int days = int((expiryTime - now) / 86400);

    ostringstream s;
    if (expiryTime < now)
    {
        s << "Your PRO membership plan expired " << -days << (days == -1 ? " day" : " days") << " ago";
    }
    else
    {
        s << "Your PRO membership plan will expire in " << days << (days == 1 ? " day." : " days.");   // 8596, 8597
    }
    title = s.str();
    header = "PRO membership plan expiring soon"; // 8598
}

bool UserAlert::PaymentReminder::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializecompressedi64(expiryTime);
    w.serializeexpansionflags();

    return true;
}

UserAlert::PaymentReminder* UserAlert::PaymentReminder::unserialize(string* d, unsigned id)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    m_time_t exp = 0;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializecompressedi64(exp) &&
        r.unserializeexpansionflags(expF, 0))
    {
        auto* pmr = new PaymentReminder(exp, id);
        pmr->setRelevant(p->relevant);
        pmr->setSeen(p->seen);
        return pmr;
    }

    return nullptr;
}

UserAlert::Takedown::Takedown(UserAlertRaw& un, unsigned int id)
    : Base(un, id)
{
    int n = un.getint(makeNameid("down"), -1);
    isTakedown = n == 1;
    isReinstate = n == 0;
    nodeHandle = un.gethandle('h', MegaClient::NODEHANDLE, UNDEF);
    pst.relevant = isTakedown || isReinstate;
}

UserAlert::Takedown::Takedown(bool down,
                              bool reinstate,
                              int /*t*/,
                              handle nh,
                              m_time_t timestamp,
                              unsigned int id):
    Base(name_id::ph, UNDEF, "", timestamp, id)
{
    isTakedown = down;
    isReinstate = reinstate;
    nodeHandle = nh;
    pst.relevant = isTakedown || isReinstate;
}

void UserAlert::Takedown::text(string& header, string& title, MegaClient* mc)
{
    updateEmail(mc);
    const char* typestring = "node";
    string name;

    std::shared_ptr<Node> node = mc->nodebyhandle(nodeHandle);
    if (node)
    {
        if (node->type == FOLDERNODE)
        {
            typestring = "folder";
        }
        else if (node->type == FILENODE)
        {
            typestring = "file";
        }

        name = node->displaypath();
    }

    if (name.empty())
    {
        char buffer[12];
        Base64::btoa((byte*)&(nodeHandle), MegaClient::NODEHANDLE, buffer);
        name = "handle ";
        name += buffer;
    }

    ostringstream s;
    if (isTakedown)
    {
        header = "Takedown notice";  //8521
        s << "Your publicly shared " << typestring << " (" << name << ") has been taken down."; //8522
    }
    else if (isReinstate)
    {
        header = "Takedown reinstated";  //8524
        s << "Your taken down " << typestring << " (" << name << ") has been reinstated."; // 8523
    }
    title = s.str();
}

bool UserAlert::Takedown::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializebool(isTakedown);
    w.serializebool(isReinstate);
    w.serializehandle(nodeHandle);
    w.serializeexpansionflags();

    return true;
}

UserAlert::Takedown* UserAlert::Takedown::unserialize(string* d, unsigned id)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    bool takedown = false;
    bool reinstate = false;
    handle h = 0;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializebool(takedown) &&
        r.unserializebool(reinstate) &&
        r.unserializehandle(h) &&
        r.unserializeexpansionflags(expF, 0))
    {
        auto* td = new Takedown(takedown, reinstate, 0, h, p->timestamp, id);
        td->setRelevant(p->relevant);
        td->setSeen(p->seen);
        return td;
    }

    return nullptr;
}

UserAlert::SetTakedown::SetTakedown(UserAlertRaw& un, unsigned int id):
    Base(un, id)
{
    int n = un.getint(MAKENAMEID2('t', 'd'), -1);
    isTakedown = n == 1;
    isReinstate = n == 0;
    reason = PublicLinkSet::apiCodeToDeletionReason(un.getint(MAKENAMEID1('c'), 0));
    setId = un.gethandle('s', MegaClient::SETHANDLE, UNDEF);
    pst.relevant = isTakedown || isReinstate;
}

UserAlert::SetTakedown::SetTakedown(bool down,
                                    bool reinstate,
                                    PublicLinkSet::LinkDeletionReason downReason,
                                    handle sId,
                                    m_time_t timestamp,
                                    unsigned int id):
    Base(name_id::ass, UNDEF, "", timestamp, id),
    isTakedown{down},
    isReinstate{reinstate},
    reason{downReason},
    setId{sId}
{
    pst.relevant = isTakedown || isReinstate;
}

void UserAlert::SetTakedown::text(string& header, string& title, MegaClient* mc)
{
    updateEmail(mc);
    const std::string name = std::invoke(
        [this, &mc]() -> std::string
        {
            const Set* set = mc->getSet(setId);
            if (set)
            {
                return set->name();
            }

            char buffer[12];
            Base64::btoa((byte*)&(setId), MegaClient::SETHANDLE, buffer);
            return std::string("set id ") + buffer;
        });

    ostringstream s;
    if (isTakedown)
    {
        header = "Takedown notice";
        s << "Your publicly shared set (" << name << ") has been taken down due to reason: "
          << PublicLinkSet::LinkDeletionReasonToString(reason) << ".";
    }
    else if (isReinstate)
    {
        header = "Takedown reinstated";
        s << "Your taken down set (" << name << ") has been reinstated.";
    }
    title = s.str();
}

bool UserAlert::SetTakedown::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializebool(isTakedown);
    w.serializebool(isReinstate);
    w.serializeu8(static_cast<uint8_t>(reason));
    w.serializehandle(setId);
    w.serializeexpansionflags();

    return true;
}

UserAlert::SetTakedown* UserAlert::SetTakedown::unserialize(string* d, unsigned id)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    bool takedown = false;
    bool reinstate = false;
    uint8_t reasonId = 0;
    handle setId = UNDEF;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializebool(takedown) && r.unserializebool(reinstate) && r.unserializeu8(reasonId) &&
        r.unserializehandle(setId) && r.unserializeexpansionflags(expF, 0))
    {
        auto* td = new SetTakedown(takedown,
                                   reinstate,
                                   static_cast<PublicLinkSet::LinkDeletionReason>(reasonId),
                                   setId,
                                   p->timestamp,
                                   id);
        td->setRelevant(p->relevant);
        td->setSeen(p->seen);
        return td;
    }

    return nullptr;
}

// For example "1 view" or "2 views"
static string countText(int64_t count, const char* noun)
{
    return std::to_string(count) + " " + noun + (count == 1 ? "" : "s");
}

UserAlert::LinkActivityStats::LinkActivityStats(UserAlertRaw& un, unsigned int id):
    Base(un, id)
{
    publicHandle = un.gethandle(name_id::ph, MegaClient::NODEHANDLE, UNDEF);
    views = un.getint64('v', 0);
    downloads = un.getint64('d', 0);
    firstAccessTime = un.getint64(makeNameid("ts"), 0);
    pst.relevant = !ISUNDEF(publicHandle);
}

UserAlert::LinkActivityStats::LinkActivityStats(handle ph,
                                                handle nh,
                                                int64_t viewCount,
                                                int64_t downloadCount,
                                                m_time_t firstAccess,
                                                m_time_t timestamp,
                                                unsigned int id):
    Base(name_id::ls, UNDEF, "", timestamp, id),
    publicHandle{ph},
    nodeHandle{nh},
    views{viewCount},
    downloads{downloadCount},
    firstAccessTime{firstAccess}
{
    pst.relevant = !ISUNDEF(publicHandle);
}

void UserAlert::LinkActivityStats::updateEmail(MegaClient* mc)
{
    if (!ISUNDEF(nodeHandle) || ISUNDEF(publicHandle))
    {
        return;
    }

    nodeHandle = mc->useralerts.nodeHandleForPublicLink(publicHandle);
}

void UserAlert::LinkActivityStats::text(string& header, string& title, MegaClient* mc)
{
    std::shared_ptr<Node> node;
    if (!ISUNDEF(nodeHandle))
    {
        node = mc->nodebyhandle(nodeHandle);
    }

    ostringstream s;
    if (node)
    {
        s << "New activity on link " << node->displayname();
    }
    else
    {
        s << "New activity on your shared link";
    }
    s << " (" << countText(views, "view") << ", " << countText(downloads, "download") << ")";

    header = "Link activity";
    title = s.str();
}

bool UserAlert::LinkActivityStats::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializehandle(publicHandle);
    w.serializehandle(nodeHandle);
    w.serializecompressedi64(views);
    w.serializecompressedi64(downloads);
    w.serializecompressedi64(firstAccessTime);
    w.serializeexpansionflags();

    return true;
}

UserAlert::LinkActivityStats* UserAlert::LinkActivityStats::unserialize(string* d, unsigned id)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    handle ph = UNDEF;
    handle nh = UNDEF;
    int64_t viewCount = 0;
    int64_t downloadCount = 0;
    int64_t firstAccess = 0;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializehandle(ph) && r.unserializehandle(nh) &&
        r.unserializecompressedi64(viewCount) && r.unserializecompressedi64(downloadCount) &&
        r.unserializecompressedi64(firstAccess) && r.unserializeexpansionflags(expF, 0))
    {
        auto* ls =
            new LinkActivityStats(ph, nh, viewCount, downloadCount, firstAccess, p->timestamp, id);
        ls->setRelevant(p->relevant);
        ls->setSeen(p->seen);
        return ls;
    }

    return nullptr;
}

UserAlert::PublicUpload::PublicUpload(UserAlertRaw& un, unsigned int id):
    Base(un, id)
{
    // The sc50 entry has only one uploaded node. updateEmail() finds out if it is a folder.
    handle h = un.gethandle('h', MegaClient::NODEHANDLE, UNDEF);
    if (!ISUNDEF(h))
    {
        fileNodeHandles.push_back(h);
    }
    pst.relevant = !ISUNDEF(h);
}

UserAlert::PublicUpload::PublicUpload(handle ph,
                                      m_time_t timestamp,
                                      unsigned int id,
                                      vector<handle>&& fileHandles,
                                      vector<handle>&& folderHandles):
    Base(name_id::puu, UNDEF, "", timestamp, id),
    parentHandle{ph},
    fileNodeHandles(std::move(fileHandles)),
    folderNodeHandles(std::move(folderHandles))
{}

void UserAlert::PublicUpload::updateEmail(MegaClient* mc)
{
    if (!ISUNDEF(parentHandle))
    {
        return;
    }

    // A "puu" entry from sc50 has no node type, so its node was noted as a file
    for (auto it = fileNodeHandles.begin(); it != fileNodeHandles.end();)
    {
        std::shared_ptr<Node> node = mc->nodebyhandle(*it);
        if (node && node->type == FOLDERNODE)
        {
            folderNodeHandles.push_back(*it);
            it = fileNodeHandles.erase(it);
        }
        else
        {
            it++;
        }
    }

    for (const auto* handles: {&fileNodeHandles, &folderNodeHandles})
    {
        for (handle h: *handles)
        {
            if (std::shared_ptr<Node> node = mc->nodebyhandle(h))
            {
                parentHandle = node->parenthandle;
                return;
            }
        }
    }
}

void UserAlert::PublicUpload::text(string& header, string& title, MegaClient* mc)
{
    std::shared_ptr<Node> folder;
    if (!ISUNDEF(parentHandle))
    {
        folder = mc->nodebyhandle(parentHandle);
    }

    if (folder)
    {
        title = nodeCountText(folderNodeHandles.size(), fileNodeHandles.size()) + " added to " +
                folder->displayname();
    }
    else
    {
        title = "New files uploaded to file request";
    }
    header = "File request";
}

bool UserAlert::PublicUpload::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializehandle(parentHandle);
    serializeHandles(w, fileNodeHandles);
    serializeHandles(w, folderNodeHandles);
    w.serializeexpansionflags();
    return true;
}

UserAlert::PublicUpload* UserAlert::PublicUpload::unserialize(string* d, unsigned id)
{
    auto p = Base::unserialize(d);
    if (!p)
    {
        return nullptr;
    }

    handle ph = UNDEF;
    vector<handle> fileHandles;
    vector<handle> folderHandles;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializehandle(ph) && unserializeHandles(r, fileHandles) &&
        unserializeHandles(r, folderHandles) && r.unserializeexpansionflags(expF, 0))
    {
        auto* pu = new PublicUpload(ph,
                                    p->timestamp,
                                    id,
                                    std::move(fileHandles),
                                    std::move(folderHandles));
        pu->setRelevant(p->relevant);
        pu->setSeen(p->seen);
        return pu;
    }

    return nullptr;
}

#ifdef ENABLE_CHAT
UserAlert::ScheduledMeetingAlert::ScheduledMeetingAlert(UserAlertRaw& un, unsigned int id):
    Base(un, id)
{
    mChatid = un.gethandle(makeNameid("cid"), MegaClient::CHATHANDLE, UNDEF);
    if (mChatid == UNDEF)
    {
        LOG_err << "ScheduledMeetingAlert user alert ctor: invalid chatid";
        assert(false);
        return;
    }

    mSchedMeetingHandle = un.gethandle(makeNameid("id"), MegaClient::CHATHANDLE, UNDEF);
    if (mSchedMeetingHandle == UNDEF)
    {
        LOG_err << "ScheduledMeetingAlert user alert ctor: invalid scheduled meeting id";
        assert(false);
        return;
    }

    // optional param parent scheduled meeting id (just for child scheduled meetings)
    mParentSchedId = un.gethandle(makeNameid("p"), MegaClient::USERHANDLE, UNDEF);

    // optional param start date time (just for child scheduled meetings)
    mStartDateTime = un.getint64(makeNameid("o"), mega_invalid_timestamp);
}

std::ostream& UserAlert::operator<<(std::ostream& oss, const UserAlert::ScheduledMeetingAlert& sma)
{
    oss << "\n\tChatid : " << toHandle(sma.mChatid)
        << "\n\tSched Meeting Id: " << toHandle(sma.mSchedMeetingHandle)
        << "\n\tParent Sched Meeting Id: " << toHandle(sma.mParentSchedId)
        << "\n\tMeeting start date time (overrides): " << sma.mStartDateTime;
    return oss;
}

string*
    UserAlert::ScheduledMeetingAlert::serializeScheduledMeeting(const userAlertsSubtype& subType,
                                                                string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializeu8(subType);
    w.serializehandle(mChatid);
    w.serializehandle(mSchedMeetingHandle);
    w.serializehandle(mParentSchedId);
    w.serializei64(mStartDateTime);
    return d;
}

UserAlert::Base* UserAlert::ScheduledMeetingAlert::unserializeScheduledMeeting(string* d,
                                                                               unsigned id)
{
    CacheableReader r(*d);
    auto b = Base::readBase(r);
    if (!b)
    {
        LOG_err << "unserializeScheduledMeeting: can't read UserAlert::Base";
        assert(false);
        return nullptr;
    }

    uint8_t subType = subtype_invalid;
    if (!r.unserializeu8(subType))
    {
        LOG_err
            << "unserializeScheduledMeeting: ill-formed mcsmp user alert (sub-type is not present)";
        assert(false);
        return nullptr;
    }

    // common fields for both New and Update
    handle chatid = UNDEF;
    handle sm = UNDEF;
    handle parentSchedId = UNDEF;
    m_time_t overrides = mega_invalid_timestamp;
    unsigned char expF[8];
    if (!r.unserializehandle(chatid) || !r.unserializehandle(sm) ||
        !r.unserializehandle(parentSchedId) || !r.unserializei64(overrides))
    {
        LOG_err << "unserialize failed";
        return nullptr;
    }
    switch (subType)
    {
        case subtype_new_Sched:
        {
            if (r.unserializeexpansionflags(expF, 0))
            {
                auto* nsm = new NewScheduledMeeting(b->userHandle,
                                                    b->timestamp,
                                                    id,
                                                    chatid,
                                                    sm,
                                                    parentSchedId,
                                                    overrides);
                nsm->setSeen(b->seen);
                nsm->setRelevant(b->relevant);
                return nsm;
            }
            else
            {
                LOG_err << "unserialize failed";
            }
            break;
        }

        case subtype_upd_Sched:
        {
            uint64_t changes = 0;
            if (r.unserializeu64(changes))
            {
                unique_ptr<UpdatedScheduledMeeting::Changeset::StrChangeset> tcs;
                if (changes & UpdatedScheduledMeeting::Changeset::CHANGE_TYPE_TITLE)
                {
                    string oldTitle, newTitle;
                    if (r.unserializestring(oldTitle) && r.unserializestring(newTitle))
                    {
                        tcs.reset(new UpdatedScheduledMeeting::Changeset::StrChangeset{oldTitle,
                                                                                       newTitle});
                    }
                }

                unique_ptr<UpdatedScheduledMeeting::Changeset::StrChangeset> tzcs;
                if (changes & UpdatedScheduledMeeting::Changeset::CHANGE_TYPE_TIMEZONE)
                {
                    string oldTz, newTz;
                    if (r.unserializestring(oldTz) && r.unserializestring(newTz))
                    {
                        tzcs.reset(
                            new UpdatedScheduledMeeting::Changeset::StrChangeset{oldTz, newTz});
                    }
                }

                unique_ptr<UpdatedScheduledMeeting::Changeset::TsChangeset> sdcs;
                if (changes & UpdatedScheduledMeeting::Changeset::CHANGE_TYPE_STARTDATE)
                {
                    m_time_t oldsd, newsd;
                    if (r.unserializei64(oldsd) && r.unserializei64(newsd))
                    {
                        sdcs.reset(
                            new UpdatedScheduledMeeting::Changeset::TsChangeset{oldsd, newsd});
                    }
                }

                unique_ptr<UpdatedScheduledMeeting::Changeset::TsChangeset> edcs;
                if (changes & UpdatedScheduledMeeting::Changeset::CHANGE_TYPE_ENDDATE)
                {
                    m_time_t olded, newed;
                    if (r.unserializei64(olded) && r.unserializei64(newed))
                    {
                        edcs.reset(
                            new UpdatedScheduledMeeting::Changeset::TsChangeset{olded, newed});
                    }
                }
                if (r.unserializeexpansionflags(expF, 0))
                {
                    auto* usm = new UpdatedScheduledMeeting(b->userHandle,
                                                            b->timestamp,
                                                            id,
                                                            chatid,
                                                            sm,
                                                            parentSchedId,
                                                            overrides,
                                                            {changes, tcs, tzcs, sdcs, edcs});
                    usm->setRelevant(b->relevant);
                    usm->setSeen(b->seen);
                    return usm;
                }
                else
                {
                    LOG_err << "unserializeexpansionflags failed";
                }
            }
            else
            {
                LOG_err << "unserialize changes failed";
            }
            break;
        }

        default:
        {
            LOG_err << "unserializeScheduledMeeting: invalid mcsmp user alert sub-type " << subType;
            assert(false);
            return nullptr;
        }
    }
    return nullptr;
}

bool UserAlert::NewScheduledMeeting::serialize(string* d) const
{
    CacheableWriter{*serializeScheduledMeeting(subtype_new_Sched, d)}.serializeexpansionflags();
    return true;
}

void UserAlert::NewScheduledMeeting::text(string& header, string& title, MegaClient* mc)
{
    Base::updateEmail(mc);
    ostringstream oss;
    oss << "New Scheduled Meeting details:" << *this << "\n\tCreated by: " << pst.userEmail;

    header = "New Scheduled Meeting";
    title = oss.str();

    LOG_debug << title;
}

UserAlert::DeletedScheduledMeeting::DeletedScheduledMeeting(UserAlertRaw& un, unsigned int id)
    : Base(un, id)
{
    mChatid = un.gethandle(makeNameid("cid"), MegaClient::CHATHANDLE, UNDEF);
    mSchedMeetingHandle = un.gethandle(makeNameid("id"), MegaClient::CHATHANDLE, UNDEF);
    if (mChatid == UNDEF)
    {
        assert(false);
        LOG_err << "DeletedScheduledMeeting user alert ctor: invalid scheduled chatid";
        return;
    }

    if (mSchedMeetingHandle == UNDEF)
    {
        assert(false);
        LOG_err << "DeletedScheduledMeeting user alert ctor: invalid scheduled meeting id";
        return;
    }
}

void UserAlert::DeletedScheduledMeeting::text(string& header, string& title, MegaClient* mc)
{
    Base::updateEmail(mc);
    ostringstream oss;
    oss << "Deleted Scheduled Meeting details:"
        << "\n\tChatid: " << toHandle(mChatid)
        << "\n\tSched Meeting Id: " << toHandle(mSchedMeetingHandle)
        << "\n\tDeleted by: " << pst.userEmail;

    header = "Deleted Scheduled Meeting";
    title = oss.str();

    LOG_debug << title;
}

bool UserAlert::DeletedScheduledMeeting::serialize(string* d) const
{
    Base::serialize(d);
    CacheableWriter w(*d);
    w.serializehandle(mChatid);
    w.serializehandle(mSchedMeetingHandle);
    w.serializeexpansionflags();

    return true;
}

UserAlert::DeletedScheduledMeeting* UserAlert::DeletedScheduledMeeting::unserialize(string* d, unsigned id)
{
    auto b = Base::unserialize(d);
    if (!b) return nullptr;

    handle chatid = UNDEF;
    handle sm = UNDEF;
    unsigned char expF[8];

    CacheableReader r(*d);
    if (r.unserializehandle(chatid)
        && r.unserializehandle(sm)
        && r.unserializeexpansionflags(expF, 0))
    {
        auto* dsm = new DeletedScheduledMeeting(b->userHandle, b->timestamp, id, chatid, sm);
        dsm->setSeen(b->seen);
        dsm->setRelevant(b->relevant);
        return dsm;
    }

    return nullptr;
}

UserAlert::UpdatedScheduledMeeting::UpdatedScheduledMeeting(UserAlertRaw& un, unsigned int id):
    ScheduledMeetingAlert(un, id)
{
    JSON auxJson = un.field(makeNameid("cs"));
    if (auxJson.pos)
    {
        if (auxJson.enterobject())
        {
            if (MegaClient::parseScheduledMeetingChangeset(&auxJson, &mUpdatedChangeset) != API_OK)
            {
                LOG_err << "UpdatedScheduledMeeting user alert ctor: error parsing cs array";
                assert(false);
                return;
            }
            auxJson.leaveobject();
        }
        else
        {
            assert(false);
            LOG_err << "UpdatedScheduledMeeting user alert ctor: Ill-formed user alert";
        }
    }
}

void UserAlert::UpdatedScheduledMeeting::text(string& header, string& title, MegaClient* mc)
{
    Base::updateEmail(mc);
    ostringstream oss;
    oss << "Updated Scheduled Meeting details:" << *this << "\n\tUpdated by: " << pst.userEmail;

    for (size_t changeBitPos = 0; changeBitPos < Changeset::CHANGE_TYPE_SIZE; ++changeBitPos)
    {
        uint64_t changeType = 1ull << changeBitPos;
        if (!mUpdatedChangeset.hasChanged(changeType)) continue;

        oss << "\n\t\t" << mUpdatedChangeset.changeToString(changeType) << " updated";
        if (changeType == Changeset::CHANGE_TYPE_TITLE && mUpdatedChangeset.getUpdatedTitle())
        {
            const auto& titleCS = mUpdatedChangeset.getUpdatedTitle();
            oss << ": previous title |" << Base64::atob(titleCS->oldValue)
                << "| new title |" << Base64::atob(titleCS->newValue) << "|";
        }

        if (changeType == Changeset::CHANGE_TYPE_TIMEZONE && mUpdatedChangeset.getUpdatedTimeZone())
        {
            const auto& tzCS = mUpdatedChangeset.getUpdatedTimeZone();
            oss << ": previous timezone |" << Base64::atob(tzCS->oldValue)
                << "| new timezone |" << Base64::atob(tzCS->newValue) << "|";
        }

        if (changeType == Changeset::CHANGE_TYPE_STARTDATE && mUpdatedChangeset.getUpdatedStartDateTime())
        {
            const auto& sdCS = mUpdatedChangeset.getUpdatedStartDateTime();
            oss << ": previous startDateTime |" << sdCS->oldValue
                << "| new startDateTime |" << sdCS->newValue << "|";
        }

        if (changeType == Changeset::CHANGE_TYPE_ENDDATE && mUpdatedChangeset.getUpdatedEndDateTime())
        {
            const auto& edCS = mUpdatedChangeset.getUpdatedEndDateTime();
            oss << ": previous endDateTime |" << edCS->oldValue
                << "| new endDateTime |" << edCS->newValue << "|";
        }
    };

    header = "Updated Scheduled Meeting";
    title = oss.str();

    LOG_debug << title;
}

bool UserAlert::UpdatedScheduledMeeting::serialize(string* d) const
{
    CacheableWriter w(*serializeScheduledMeeting(subtype_upd_Sched, d));

    w.serializeu64(static_cast<uint64_t>(mUpdatedChangeset.getChanges()));

    if (mUpdatedChangeset.hasChanged(Changeset::CHANGE_TYPE_TITLE) && mUpdatedChangeset.getUpdatedTitle())
    {
        const auto& titleCS = mUpdatedChangeset.getUpdatedTitle();
        w.serializestring(titleCS->oldValue);
        w.serializestring(titleCS->newValue);
    }

    if (mUpdatedChangeset.hasChanged(Changeset::CHANGE_TYPE_TIMEZONE) && mUpdatedChangeset.getUpdatedTimeZone())
    {
        const auto& tzCS = mUpdatedChangeset.getUpdatedTimeZone();
        w.serializestring(tzCS->oldValue);
        w.serializestring(tzCS->newValue);
    }

    if (mUpdatedChangeset.hasChanged(Changeset::CHANGE_TYPE_STARTDATE) && mUpdatedChangeset.getUpdatedStartDateTime())
    {
        const auto& sdCS = mUpdatedChangeset.getUpdatedStartDateTime();
        w.serializei64(sdCS->oldValue);
        w.serializei64(sdCS->newValue);
    }

    if (mUpdatedChangeset.hasChanged(Changeset::CHANGE_TYPE_ENDDATE) && mUpdatedChangeset.getUpdatedEndDateTime())
    {
        const auto& edCS = mUpdatedChangeset.getUpdatedEndDateTime();
        w.serializei64(edCS->oldValue);
        w.serializei64(edCS->newValue);
    }

    w.serializeexpansionflags();

    return true;
}

UserAlert::UpdatedScheduledMeeting::Changeset::Changeset(const std::bitset<CHANGE_TYPE_SIZE>& _bs,
                                                         unique_ptr<StrChangeset>& _titleCS,
                                                         unique_ptr<StrChangeset>& _tzCS,
                                                         unique_ptr<TsChangeset>& _sdCS,
                                                         unique_ptr<TsChangeset>& _edCS)
    : mUpdatedFields(_bs),
      mUpdatedTitle(std::move(_titleCS)),
      mUpdatedTimeZone(std::move(_tzCS)),
      mUpdatedStartDateTime(std::move(_sdCS)),
      mUpdatedEndDateTime(std::move(_edCS))
{
    if (!invariant())
    {
        LOG_err << "ScheduledMeetings: Ill-formed Changeset construction";
        assert(false);
    }
}

string UserAlert::UpdatedScheduledMeeting::Changeset::changeToString(uint64_t changeType) const
{
    switch (changeType)
    {
    case CHANGE_TYPE_TITLE:        return "Title";
    case CHANGE_TYPE_DESCRIPTION:  return "Description";
    case CHANGE_TYPE_CANCELLED:    return "Cancelled";
    case CHANGE_TYPE_TIMEZONE:     return "TimeZone";
    case CHANGE_TYPE_STARTDATE:    return "StartDate";
    case CHANGE_TYPE_ENDDATE:      return "EndDate";
    case CHANGE_TYPE_RULES:        return "Rules";
    default:                       return "Unexpected Field";
    }
}

void UserAlert::UpdatedScheduledMeeting::Changeset::addChange(uint64_t changeType,
                             UpdatedScheduledMeeting::Changeset::StrChangeset* sSet,
                             UpdatedScheduledMeeting::Changeset::TsChangeset* tSet)
{
    mUpdatedFields |= changeType;
    switch (changeType)
    {
        case CHANGE_TYPE_TITLE:
            if (sSet) { mUpdatedTitle.reset(new StrChangeset{sSet->oldValue, sSet->newValue}); }
            break;
        case CHANGE_TYPE_TIMEZONE:
            if (sSet) { mUpdatedTimeZone.reset(new StrChangeset{sSet->oldValue, sSet->newValue}); }
            break;
        case CHANGE_TYPE_STARTDATE:
            if (tSet) { mUpdatedStartDateTime.reset(new TsChangeset{tSet->oldValue, tSet->newValue}); }
            break;
        case CHANGE_TYPE_ENDDATE:
            if (tSet) { mUpdatedEndDateTime.reset(new TsChangeset{tSet->oldValue, tSet->newValue}); }
            break;
        case CHANGE_TYPE_DESCRIPTION:
        case CHANGE_TYPE_CANCELLED:
        case CHANGE_TYPE_RULES:
            break;
        default:
            mUpdatedFields &= ~changeType;
            break;
    }
    if (!invariant())
    {
        LOG_err << "ScheduledMeetings: Ill-formed update changeset received";
        assert(false);
    }
}
#endif

UserAlerts::UserAlerts(MegaClient& cmc)
    : mc(cmc)
    , nextid(0)
    , begincatchup(false)
    , catchupdone(false)
    , catchup_last_timestamp(0)
    , lsn(UNDEF)
    , fsn(UNDEF)
    , lastTimeDelta(0)
    , provisionalmode(false)
    , notingSharedNodes(false)
    , ignoreNodesUnderShare(UNDEF)
{
}

unsigned int UserAlerts::nextId()
{
    return ++nextid;
}

void UserAlerts::ff::squash(const ff &rhs)
{
    areNodeVersions(rhs.areNodeVersions());
    std::for_each(std::begin(rhs.alertTypePerFileNode), std::end(rhs.alertTypePerFileNode),
                  [this](const std::pair<handle, nameid>& p) { alertTypePerFileNode[p.first] = p.second; });
    std::for_each(std::begin(rhs.alertTypePerFolderNode), std::end(rhs.alertTypePerFolderNode),
                  [this](const std::pair<handle, nameid>& p) { alertTypePerFolderNode[p.first] = p.second; });
}

bool UserAlerts::isUnwantedAlert(nameid type, int action)
{
    using namespace UserAlert;

    if (type == name_id::put || type == name_id::share || type == name_id::dshare)
    {
        if (!flags.cloud_enabled) {
            return true;
        }
    }
    else if (type == name_id::c || type == name_id::ipc || type == name_id::upci ||
             type == name_id::upco)
    {
        if (!flags.contacts_enabled) {
            return true;
        }
    }

    if (type == name_id::put)
    {
        return !flags.cloud_newfiles;
    }
    else if (type == name_id::share)
    {
        return !flags.cloud_newshare;
    }
    else if (type == name_id::dshare)
    {
        return !flags.cloud_delshare;
    }
    else if (type == name_id::ipc)
    {
        return !flags.contacts_fcrin;
    }
    else if (type == name_id::c)
    {
        return (action == -1 || action == 0) && !flags.contacts_fcrdel;
    }
    else if (type == name_id::upco)
    {
        return (action == -1 || action == 2) && !flags.contacts_fcracpt;
    }

    return false;
}

void UserAlerts::add(UserAlertRaw& un)
{
    using namespace UserAlert;
    namespace u = UserAlert;
    Base* unb = NULL;

    switch (un.t) {
    case name_id::ipc:
        unb = new IncomingPendingContact(un, nextId());
        break;
    case name_id::c:
        unb = new ContactChange(un, nextId());
        break;
    case name_id::upci:
        unb = new UpdatedPendingContactIncoming(un, nextId());
        break;
    case name_id::upco:
        unb = new UpdatedPendingContactOutgoing(un, nextId());
        break;
    case name_id::share:
        unb = new u::NewShare(un, nextId());
        break;
    case name_id::dshare:
        unb = new DeletedShare(un, nextId());
        break;
    case name_id::put:
        unb = new NewSharedNodes(un, nextId());
        break;
    case name_id::d:
        unb = new RemovedSharedNode(un, nextId());
        break;
    case name_id::u:
        unb = new UpdatedSharedNode(un, nextId());
        break;
    case name_id::psts:
    case name_id::psts_v2:
        unb = new Payment(un, nextId());
        break;
    case name_id::pses:
        unb = new PaymentReminder(un, nextId());
        break;
    case name_id::ph:
        unb = new Takedown(un, nextId());
        break;
    case name_id::ass:
        unb = new SetTakedown(un, nextId());
        break;
    case name_id::ls:
        unb = new LinkActivityStats(un, nextId());
        break;
    case name_id::puu:
        unb = new PublicUpload(un, nextId());
        break;
#ifdef ENABLE_CHAT
    case name_id::mcsmp:
    {
        if (!un.has(makeNameid("cs"))) // if cs is not present, is a new scheduled meeting
        {
            unb = new NewScheduledMeeting(un, nextId());
        }
        else
        {
            unb = new UpdatedScheduledMeeting(un, nextId());
        }
    }
    break;
    case name_id::mcsmr:
        unb = new DeletedScheduledMeeting(un, nextId());
        break;
#endif
    default:
        unb = NULL;   // If it's a notification type we do not recognise yet
    }

    if (unb)
    {
        // add() needs the seen state to decide if the alert can be combined with the previous one
        unb->setSeen(unb->ts() + lastTimeDelta < m_time());
        add(unb);
    }
}

UserAlert::Base* UserAlerts::findAlertToCombineWith(const UserAlert::Base* a, nameid t) const
{
    if (a->type == t)
    {
        auto ait = std::find_if(alerts.rbegin(), alerts.rend(), [](UserAlert::Base* b) { return !b->removed(); });
        return ait != alerts.rend() && (*ait)->type == t ? *ait : nullptr;
    }

    return nullptr;
}

template<typename NodesAlert>
void UserAlerts::combineNodeAlerts(NodesAlert* previous, NodesAlert* added)
{
    previous->fileNodeHandles.insert(end(previous->fileNodeHandles),
                                     begin(added->fileNodeHandles),
                                     end(added->fileNodeHandles));
    previous->folderNodeHandles.insert(end(previous->folderNodeHandles),
                                       begin(added->folderNodeHandles),
                                       end(added->folderNodeHandles));
    LOG_debug << "Merged user alert, type " << added->type << " ts " << added->ts();

    notifyAlert(previous, false, 0);

    delete added;
}

void UserAlerts::add(UserAlert::Base* unb)
{
    // Alerts received by this function should be persisted when coming from sc50 and action packets,
    // but not when being just loaded from persistent db.

    // unb is either directly from notification json, or constructed from actionpacket.
    // We take ownership.

    if (unb && unb->type == name_id::pses)
    {
        auto* pmr = static_cast<UserAlert::PaymentReminder*>(unb);
        if (shouldDropStalePaymentReminder(mc, *pmr))
        {
            if (unb->dbid)
            {
                unb->setRelevant(false);
                unb->setRemoved();
                mc.persistAlert(unb);
            }
            delete unb;
            return;
        }
    }

    if (provisionalmode)
    {
        provisionals.push_back(unb);
        return;
    }

    if (!catchupdone && unb->ts() > catchup_last_timestamp)
    {
        catchup_last_timestamp = unb->ts();
    }
    else if (catchupdone && unb->ts() < catchup_last_timestamp)
    {
        // this is probably a duplicate from the initial set, generated from normal sc packets
        LOG_warn << "discarding duplicate user alert of type " << unb->type;
        delete unb;
        return;
    }

    // attempt to combine with previous NewSharedNodes
    UserAlert::Base* cmb = findAlertToCombineWith(unb, name_id::put);
    if (cmb)
    {
        // If it's file/folders added, and the prior one is for the same user and within 5 mins then we can combine instead
        UserAlert::NewSharedNodes* np = dynamic_cast<UserAlert::NewSharedNodes*>(unb);
        UserAlert::NewSharedNodes* op = dynamic_cast<UserAlert::NewSharedNodes*>(cmb);
        if (np && op)
        {
            if (np->user() == op->user() && np->ts() - op->ts() < 300 &&
                np->parentHandle == op->parentHandle && !ISUNDEF(np->parentHandle))
            {
                combineNodeAlerts(op, np);
                return;
            }
        }
    }

    // attempt to combine with previous PublicUpload
    cmb = findAlertToCombineWith(unb, name_id::puu);
    if (cmb)
    {
        // Uploads to the same folder within 5 mins are combined, if the user saw both or none of
        // them. A new upload must not be hidden in an alert that the user already saw.
        UserAlert::PublicUpload* np = dynamic_cast<UserAlert::PublicUpload*>(unb);
        UserAlert::PublicUpload* op = dynamic_cast<UserAlert::PublicUpload*>(cmb);
        if (np && op && np->seen() == op->seen())
        {
            // the parent of an upload from sc50 is known only from its node
            np->updateEmail(&mc);
            if (np->ts() - op->ts() < 300 && np->parentHandle == op->parentHandle &&
                !ISUNDEF(np->parentHandle))
            {
                combineNodeAlerts(op, np);
                return;
            }
        }
    }

    // attempt to combine with previous RemovedSharedNode
    cmb = findAlertToCombineWith(unb, name_id::d);
    if (cmb)
    {
        // If it's file/folders removed, and the prior one is for the same user and within 5 mins then we can combine instead
        UserAlert::RemovedSharedNode* nd = dynamic_cast<UserAlert::RemovedSharedNode*>(unb);
        UserAlert::RemovedSharedNode* od = dynamic_cast<UserAlert::RemovedSharedNode*>(cmb);
        if (nd && od)
        {
            if (nd->user() == od->user() && nd->ts() - od->ts() < 300)
            {
                od->nodeHandles.insert(end(od->nodeHandles), begin(nd->nodeHandles), end(nd->nodeHandles));
                LOG_debug << "Merged user alert, type " << nd->type << " ts " << nd->ts();

                notifyAlert(od, false, 0);

                delete unb;
                return;
            }
        }
    }

    // attempt to combine with previous UpdatedSharedNode
    cmb = findAlertToCombineWith(unb, name_id::u);
    if (cmb)
    {
        // If it's file/folders updated, and the prior one is for the same user and within 5 mins then we can combine instead
        UserAlert::UpdatedSharedNode* nd = dynamic_cast<UserAlert::UpdatedSharedNode*>(unb);
        UserAlert::UpdatedSharedNode* od = dynamic_cast<UserAlert::UpdatedSharedNode*>(cmb);
        if (nd && od)
        {
            if (nd->user() == od->user() && nd->ts() - od->ts() < 300)
            {
                od->nodeHandles.insert(end(od->nodeHandles), begin(nd->nodeHandles), end(nd->nodeHandles));
                LOG_debug << "Merged user alert, type " << nd->type << " ts " << nd->ts();

                notifyAlert(od, false, 0);

                delete unb;
                return;
            }
        }
    }

    // check for previous Payment-Reminder-s to ignore
    if (!alerts.empty() && (unb->type == name_id::psts || unb->type == name_id::psts_v2) &&
        static_cast<UserAlert::Payment*>(unb)->success)
    {
        // if a successful payment is made then hide/remove any reminders received
        for (auto& a: alerts)
        {
            if (a->type == name_id::pses && a->ts() <= unb->ts())
            {
                a->setRelevant(false);
                a->setRemoved();
                // add it into useralertnotify for purgescalerts to process later
                // so it can be actually removed
                notifyAlert(a, a->seen(), 0);
            }
        }
    }

    // check for previous Payment that would invalidate a Payment-Reminder
    else if (!alerts.empty() && unb->type == name_id::pses)
    {
        // if a successful payment was made later, then ignore this reminder
        for (auto& a: alerts)
        {
            if ((a->type == name_id::psts || a->type == name_id::psts_v2) &&
                static_cast<UserAlert::Payment*>(a)->success && a->ts() >= unb->ts())
            {
                delete unb;
                return;
            }
        }
    }

    unb->updateEmail(&mc);
    alerts.push_back(unb);
    LOG_debug << "Added user alert, type " << alerts.back()->type << " ts " << alerts.back()->ts();

    notifyAlert(unb, unb->seen(), 0);   // do not touch seen here, but tag
}

void UserAlerts::purgeStalePaymentReminders()
{
    for (auto* alert: alerts)
    {
        if (!alert || alert->removed() || alert->type != name_id::pses)
        {
            continue;
        }

        auto* pmr = static_cast<UserAlert::PaymentReminder*>(alert);
        if (!shouldDropStalePaymentReminder(mc, *pmr))
        {
            continue;
        }

        alert->setRelevant(false);
        alert->setRemoved();
        notifyAlert(alert, alert->seen(), 0);
    }
}

void UserAlerts::startprovisional()
{
    provisionalmode = true;
}

void UserAlerts::evalprovisional(handle originatinguser)
{
    provisionalmode = false;
    for (unsigned i = 0; i < provisionals.size(); ++i)
    {
        if (provisionals[i]->checkprovisional(originatinguser, &mc))
        {
            add(provisionals[i]);
        }
        else
        {
            delete provisionals[i];
        }
    }
    provisionals.clear();
}


void UserAlerts::beginNotingSharedNodes()
{
    notingSharedNodes = true;
    notedSharedNodes.clear();
}

void UserAlerts::beginNotingOwnNodes()
{
    notingOwnNodes = true;
    notedOwnNodes.clear();
    notedPublicUploadFolder = UNDEF;
}

void UserAlerts::notePublicUploadFolder(handle publicHandle)
{
    notedPublicUploadFolder = publicHandle;
}

void UserAlerts::noteOwnNode(int type, m_time_t ts, Node* n)
{
    if (!catchupdone || !notingOwnNodes || !n || (type != FILENODE && type != FOLDERNODE))
    {
        return;
    }

    // older versions of a file are not new uploads
    if (n->parent && n->parent->type == FILENODE)
    {
        return;
    }

    notedOwnNodes.push_back({n->nodehandle, n->parenthandle, ts, type == FOLDERNODE});
}

void UserAlerts::addPublicUploadAlerts()
{
    map<handle, ff> nodesByParent;
    std::set<handle> newFolders;
    for (const NotedOwnNode& noted: notedOwnNodes)
    {
        ff& f = nodesByParent[noted.parentHandle];
        if (noted.isFolder)
        {
            f.alertTypePerFolderNode[noted.nodeHandle] = name_id::puu;
            newFolders.insert(noted.nodeHandle);
        }
        else
        {
            f.alertTypePerFileNode[noted.nodeHandle] = name_id::puu;
        }

        if (!f.timestamp || (noted.timestamp && noted.timestamp < f.timestamp))
        {
            f.timestamp = noted.timestamp;
        }
    }

    for (auto& [parentHandle, f]: nodesByParent)
    {
        // An uploaded folder is counted in the folder it was uploaded to, not its content
        if (newFolders.count(parentHandle))
        {
            continue;
        }

        add(new UserAlert::PublicUpload(parentHandle,
                                        f.timestamp,
                                        nextId(),
                                        f.fileHandles(),
                                        f.folderHandles()));
    }
}

void UserAlerts::clearNotedOwnMembers()
{
    // Keep the memory of a usual packet for the next one, but not the memory of a large tree
    constexpr size_t maxKeptNotedOwnNodes = 1024;
    if (notedOwnNodes.capacity() > maxKeptNotedOwnNodes)
    {
        vector<NotedOwnNode>().swap(notedOwnNodes);
    }
    else
    {
        notedOwnNodes.clear();
    }
    notedPublicUploadFolder = UNDEF;
    notingOwnNodes = false;
}

void UserAlerts::convertNotedOwnNodes()
{
    if (catchupdone && notingOwnNodes && !ISUNDEF(notedPublicUploadFolder))
    {
        addPublicUploadAlerts();
    }
    clearNotedOwnMembers();
}

void UserAlerts::noteSharedNode(handle user, int type, m_time_t ts, Node* n, nameid alertType)
{
    if (catchupdone && notingSharedNodes && (type == FILENODE || type == FOLDERNODE))
    {
        assert(!ISUNDEF(user));

        if (!ISUNDEF(ignoreNodesUnderShare) && (alertType != name_id::d))
        {
            // don't make alerts on files/folders already in the new share
            for (Node* p = n; p != NULL; p = p->parent.get())
            {
                if (p->nodehandle == ignoreNodesUnderShare)
                    return;
            }
        }

        ff& f = notedSharedNodes[make_pair(user, n ? n->parenthandle : UNDEF)];
        if (n && type == FOLDERNODE)
        {
            f.alertTypePerFolderNode[n->nodehandle] = alertType;
        }
        else if (n && type == FILENODE)
        {
            f.alertTypePerFileNode[n->nodehandle] = alertType;
	    f.areNodeVersions(n && n->parent && n->parent->type == FILENODE);
        }
        // there shouldn't be any other types

        if (!f.timestamp || (ts && ts < f.timestamp))
        {
            f.timestamp = ts;
        }
    }
}

bool UserAlerts::isConvertReadyToAdd(handle originatingUser) const
{
    return catchupdone && notingSharedNodes && (originatingUser != mc.me);
}

void UserAlerts::convertNotedSharedNodes(bool added)
{
    using namespace UserAlert;
    for (notedShNodesMap::iterator i = notedSharedNodes.begin(); i != notedSharedNodes.end(); ++i)
    {
        auto&& fileHandles = i->second.fileHandles();
        auto&& folderHandles = i->second.folderHandles();
        if (added)
        {
            add(new NewSharedNodes(i->first.first, i->first.second, i->second.timestamp, nextId(),
                                   std::move(fileHandles), std::move(folderHandles)));
        }
        else
        {
            std::move(folderHandles.begin(), folderHandles.end(), std::back_inserter(fileHandles));
            add(new RemovedSharedNode(i->first.first, m_time(), nextId(), std::move(fileHandles)));
        }
    }
}

void UserAlerts::clearNotedSharedMembers()
{
    notedSharedNodes.clear();
    notingSharedNodes = false;
    ignoreNodesUnderShare = UNDEF;
}

// make a notification out of the shared nodes noted
void UserAlerts::convertNotedSharedNodes(bool added, handle originatingUser)
{
    if (isConvertReadyToAdd(originatingUser))
    {
        convertNotedSharedNodes(added);
    }
    clearNotedSharedMembers();
}

void UserAlerts::ignoreNextSharedNodesUnder(handle h)
{
    ignoreNodesUnderShare = h;
}

pair<bool, UserAlert::handle_alerttype_map_t::difference_type>
UserAlerts::findNotedSharedNodeIn(handle nodeHandle, const notedShNodesMap& notedSharedNodesMap) const
{
    auto it = find_if(begin(notedSharedNodesMap), end(notedSharedNodesMap),
                        [nodeHandle](const pair<pair<handle, handle>, ff>& element)
                        {
                            const auto& fileAlertTypes = element.second.alertTypePerFileNode;
                            const auto& folderAlertTypes = element.second.alertTypePerFolderNode;
                            return (std::distance(fileAlertTypes.find(nodeHandle), end(fileAlertTypes))
                                || std::distance(folderAlertTypes.find(nodeHandle), end(folderAlertTypes)));
                        });

    return make_pair(it != end(notedSharedNodesMap), std::distance(begin(notedSharedNodesMap), it));
}

bool UserAlerts::containsRemovedNodeAlert(handle nh, const UserAlert::Base* a) const
{
    const UserAlert::RemovedSharedNode* delNodeAlert = dynamic_cast<const UserAlert::RemovedSharedNode*>(a);
    if (!delNodeAlert) return false;

    return (find(begin(delNodeAlert->nodeHandles), end(delNodeAlert->nodeHandles), nh)
            != end(delNodeAlert->nodeHandles));
}

UserAlert::NewSharedNodes* UserAlerts::eraseNodeHandleFromNewShareNodeAlert(handle nh, UserAlert::Base* a)
{
    UserAlert::NewSharedNodes* nsna = dynamic_cast<UserAlert::NewSharedNodes*>(a);

    if (nsna)
    {
        auto it = find(begin(nsna->fileNodeHandles), end(nsna->fileNodeHandles), nh);
        if (it != end(nsna->fileNodeHandles))
        {
            nsna->fileNodeHandles.erase(it);
            return nsna;
        }
        // no need to check nsna->folderNodeHandles since folders do not support versioning
    }

    return nullptr;
}

UserAlert::RemovedSharedNode* UserAlerts::eraseNodeHandleFromRemovedSharedNode(handle nh, UserAlert::Base* a)
{
    UserAlert::RemovedSharedNode* rsna = dynamic_cast<UserAlert::RemovedSharedNode*>(a);

    if (rsna)
    {
        auto it = find(begin(rsna->nodeHandles), end(rsna->nodeHandles), nh);
        if (it != end(rsna->nodeHandles))
        {
            rsna->nodeHandles.erase(it);
            return rsna;
        }
    }

    return nullptr;
}

bool UserAlerts::isSharedNodeNotedAsRemoved(handle nodeHandleToFind) const
{
    // check first in the stash
    return isSharedNodeNotedAsRemovedFrom(nodeHandleToFind, deletedSharedNodesStash)
        || isSharedNodeNotedAsRemovedFrom(nodeHandleToFind, notedSharedNodes);
}

bool UserAlerts::isSharedNodeNotedAsRemovedFrom(handle nodeHandleToFind,
                                                const notedShNodesMap& notedSharedNodesMap) const
{
    using handletoalert_t = UserAlert::handle_alerttype_map_t;
    if (catchupdone && notingSharedNodes)
    {
        auto itToNotedSharedNodes = find_if(begin(notedSharedNodesMap),
                                                 end(notedSharedNodesMap),
        [nodeHandleToFind](const pair<pair<handle, handle>, ff>& element)
        {
            const handletoalert_t& fileAlertTypes = element.second.alertTypePerFileNode;
            auto itToFileNodeHandleAndAlertType = fileAlertTypes.find(nodeHandleToFind);
            const handletoalert_t& folderAlertTypes = element.second.alertTypePerFolderNode;
            auto itToFolderNodeHandleAndAlertType = folderAlertTypes.find(nodeHandleToFind);

            bool isInFileNodes = ((itToFileNodeHandleAndAlertType != end(fileAlertTypes)) &&
                                  (itToFileNodeHandleAndAlertType->second == name_id::d));

            // shortcircuit in case it was already found
            bool isInFolderNodes =
                isInFileNodes || ((itToFolderNodeHandleAndAlertType != end(folderAlertTypes)) &&
                                  (itToFolderNodeHandleAndAlertType->second == name_id::d));

            return (isInFileNodes || isInFolderNodes);
        });

        return itToNotedSharedNodes != end(notedSharedNodesMap);
    }
    return false;
}

bool UserAlerts::removeNotedSharedNodeFrom(notedShNodesMap::iterator itToStashedNodeToRemove, Node* nodeToRemove, notedShNodesMap& notedSharedNodesMap)
{
    if (itToStashedNodeToRemove != end(notedSharedNodesMap))
    {
        ff& f = itToStashedNodeToRemove->second;
        if (nodeToRemove->type == FOLDERNODE)
        {
            f.alertTypePerFolderNode.erase(nodeToRemove->nodehandle);
        }
        else if (nodeToRemove->type == FILENODE)
        {
            f.alertTypePerFileNode.erase(nodeToRemove->nodehandle);
        }
        // there shouldn't be any other type

        if (f.alertTypePerFolderNode.empty() && f.alertTypePerFileNode.empty())
        {
            notedSharedNodesMap.erase(itToStashedNodeToRemove);
        }
        return true;
    }
    return false;
}

bool UserAlerts::removeNotedSharedNodeFrom(Node* n, notedShNodesMap& notedSharedNodesMap)
{
    if (catchupdone && notingSharedNodes)
    {
        auto found = findNotedSharedNodeIn(n->nodehandle, notedSharedNodesMap);
        if (found.first)
        {
            auto it = notedSharedNodesMap.begin();
            std::advance(it, found.second);
            return removeNotedSharedNodeFrom(it, n, notedSharedNodesMap);
        }
    }
    return false;
}

bool UserAlerts::setNotedSharedNodeToUpdate(Node* nodeToChange)
{
    // noted nodes stash contains only deleted noted nodes, thus, we only check noted nodes map
    if (catchupdone && notingSharedNodes && !notedSharedNodes.empty())
    {
        auto found = findNotedSharedNodeIn(nodeToChange->nodehandle, notedSharedNodes);
        if (!found.first) return false;
        auto itToNotedSharedNodes = notedSharedNodes.begin();
        std::advance(itToNotedSharedNodes, found.second);
        if (itToNotedSharedNodes == end(notedSharedNodes)) return false;

        add(new UserAlert::UpdatedSharedNode(itToNotedSharedNodes->first.first,
                                             itToNotedSharedNodes->second.timestamp,
                                             nextId(),
                                             {nodeToChange->nodehandle}));
        if (removeNotedSharedNodeFrom(itToNotedSharedNodes, nodeToChange, notedSharedNodes))
        {
            LOG_debug << "Node with node handle |" << nodeToChange->nodehandle << "| removed from annotated node add-alerts and update-alert created in its place";
        }
        return true;
    }
    return false;
}

bool UserAlerts::isHandleInAlertsAsRemoved(handle nodeHandleToFind) const
{
    std::function<bool (UserAlert::Base*)> isAlertWithTypeRemoved =
        [nodeHandleToFind, this](UserAlert::Base* alertToCheck)
            {
                return !alertToCheck->removed() && containsRemovedNodeAlert(nodeHandleToFind, alertToCheck);
            };

    std::string debug_msg = "Found removal-alert with nodehandle |" + std::to_string(nodeHandleToFind) + "| in ";
    // check in existing alerts
    if (find_if(begin(alerts), end(alerts), isAlertWithTypeRemoved) != end(alerts))
    {
        LOG_debug << debug_msg << "alerts";
        return true;
    }

    // check in existing notifications meant to become alerts
    if (find_if(begin(useralertnotify), end(useralertnotify), isAlertWithTypeRemoved)
        != end(useralertnotify))
    {
        LOG_debug << debug_msg << "useralertnotify";
        return true;
    }

    // check in annotated changes pending to become notifications to become alerts
    if (isSharedNodeNotedAsRemoved(nodeHandleToFind))
    {
        LOG_debug << debug_msg << "stash or noted nodes";
        return true;
    }

    return false;
}

void UserAlerts::removeNodeAlerts(Node* nodeToRemoveAlert)
{
    if (!nodeToRemoveAlert)
    {
        LOG_err << "Unable to remove alerts for node. Empty Node* passed.";
        return;
    }

    // Remove nodehandle for NewShareNodes and/or RemovedSharedNodes, releasing the alert if gets empty
    handle nodeHandleToRemove = nodeToRemoveAlert->nodehandle;
    std::string debug_msg = "Suppressed alert for node with handle |"
        + toNodeHandle(nodeHandleToRemove) + "| found as a ";
    for (UserAlert::Base* alertToCheck : alerts)
    {
        if (auto pNewSN = eraseNodeHandleFromNewShareNodeAlert(nodeHandleToRemove, alertToCheck))
        {
            LOG_debug << debug_msg << "new-alert type";
            if (pNewSN->fileNodeHandles.empty() && pNewSN->folderNodeHandles.empty())
            {
                pNewSN->setRemoved();
            }

            notifyAlert(pNewSN, pNewSN->seen(), pNewSN->tag);
        }
        else if (auto pRemovedSN = eraseNodeHandleFromRemovedSharedNode(nodeHandleToRemove, alertToCheck))
        {
            LOG_debug << debug_msg << "removal-alert type";
            if (pRemovedSN->nodeHandles.empty())
            {
                pRemovedSN->setRemoved();
            }

            notifyAlert(pRemovedSN, pRemovedSN->seen(), pRemovedSN->tag); // do not touch seen or tag // was updated, so persist it
        }
    }

    // remove from annotated changes pending to become notifications to become alerts
    if (removeNotedSharedNodeFrom(nodeToRemoveAlert, deletedSharedNodesStash))
    {
        LOG_debug << debug_msg << "removal-alert in the stash";
    }
    if (removeNotedSharedNodeFrom(nodeToRemoveAlert, notedSharedNodes))
    {
        LOG_debug << debug_msg << "new-alert in noted nodes";
    }
}

void UserAlerts::setNewNodeAlertToUpdateNodeAlert(Node* nodeToUpdate)
{
    if (!nodeToUpdate)
    {
        LOG_err << "Unable to set alert new-alert node to update-alert. Empty node* passed";
        return;
    }

    // Remove nodehandle for NewShareNodes that are an update; if the alert is empty after the
    // removal, it must be released
    handle nodeHandleToUpdate = nodeToUpdate->nodehandle;
    std::string debug_msg = "New-alert replaced by update-alert for nodehandle |"
        + std::to_string(nodeHandleToUpdate) + "|";
    vector<UserAlert::NewSharedNodes*> newSNToConvertToUpdatedSN;
    for (UserAlert::Base* alertToCheck : alerts)
    {
        bool ret = false;
        if (auto pNewSN = eraseNodeHandleFromNewShareNodeAlert(nodeHandleToUpdate, alertToCheck))
        {
            bool emptyAlert = pNewSN->fileNodeHandles.empty() && pNewSN->folderNodeHandles.empty();
            LOG_debug << debug_msg << " there are " << (ret ? "no " : "") << " remaining alters for this folder";

            if (emptyAlert) pNewSN->setRemoved();
            newSNToConvertToUpdatedSN.push_back(pNewSN);
        }
    }

    // Create proper UpdateSharedNodes
    for(auto n : newSNToConvertToUpdatedSN)
    {
        // for an update alert, only files are relevant because folders are not versioned
        add(new UserAlert::UpdatedSharedNode(n->user(), n->ts(), nextId(), {nodeHandleToUpdate}));
    }
    newSNToConvertToUpdatedSN.clear();

    // Remove NewSharedNode alert from noted node alerts
    if (setNotedSharedNodeToUpdate(nodeToUpdate))
    {
        LOG_verbose << debug_msg << " new-alert found in noted nodes";
    }
}

void UserAlerts::purgeNodeVersionsFromStash()
{
    auto& stash = deletedSharedNodesStash;
    if (stash.empty()) return;

    std::vector<notedShNodesMap::const_iterator> vers;
    for(auto stashIt = std::begin(stash); stashIt != std::end(stash); ++stashIt)
    {
        if (stashIt->second.areNodeVersions()) vers.push_back(stashIt);
    }

    std::for_each(std::begin(vers), std::end(vers), [&stash](notedShNodesMap::const_iterator it) { stash.erase(it); });
}

void UserAlerts::convertStashedDeletedSharedNodes()
{
    if (deletedSharedNodesStash.empty()) return;

    notedSharedNodes = deletedSharedNodesStash;
    deletedSharedNodesStash.clear();

    convertNotedSharedNodes(false);

    clearNotedSharedMembers();
    LOG_debug << "Removal-alert noted-nodes stashed alert notifications converted to notifications";
}

bool UserAlerts::isDeletedSharedNodesStashEmpty() const
{
    return deletedSharedNodesStash.empty();
}

void UserAlerts::stashDeletedNotedSharedNodes(handle originatingUser)
{
    if (isConvertReadyToAdd(originatingUser))
    {
        std::for_each(std::begin(notedSharedNodes), std::end(notedSharedNodes), [this](const std::pair<std::pair<handle, handle>, ff> p)
        {
            deletedSharedNodesStash[p.first].squash(p.second);
        });
    }

    clearNotedSharedMembers();
    LOG_verbose << "Removal-alert noted-nodes alert notifications stashed";
}

handle UserAlerts::nodeHandleForPublicLink(handle publicHandle)
{
    if (ISUNDEF(publicHandle))
    {
        return UNDEF;
    }

    if (!mNodeHandleByPublicHandle)
    {
        const auto nodes = mc.mNodeManager.getNodesWithLinks();
        // Session resume reads alerts before it loads nodes. Do not remember that empty result.
        if (nodes.empty() && mc.mNodeManager.getNodeCount() == 0)
        {
            return UNDEF;
        }

        std::unordered_map<handle, handle> byPublicHandle;
        byPublicHandle.reserve(nodes.size());
        for (const std::shared_ptr<Node>& node: nodes)
        {
            if (!node || !node->plink || ISUNDEF(node->plink->ph))
            {
                continue;
            }
            byPublicHandle.emplace(node->plink->ph, node->nodehandle);
        }
        LOG_debug << "Loaded " << byPublicHandle.size() << " public links for link activity";
        mNodeHandleByPublicHandle = std::move(byPublicHandle);
    }

    const auto found = mNodeHandleByPublicHandle->find(publicHandle);
    if (found == mNodeHandleByPublicHandle->end())
    {
        return UNDEF;
    }
    return found->second;
}

// process server-client notifications
bool UserAlerts::procsc_useralert(JSON& jsonsc)
{
    // Drop a map from an earlier load. This catchup fills it again on the first link activity.
    mNodeHandleByPublicHandle.reset();
    const auto dropPublicLinkNodes = makeScopedDestructor(
        [this]()
        {
            mNodeHandleByPublicHandle.reset();
        });

    // "ltd" comes after "c", so the alerts are added only when the whole response is read
    vector<UserAlertRaw> rawAlerts;
    auto addRawAlerts = [this, &rawAlerts]()
    {
        for (auto& un: rawAlerts)
        {
            add(un);
        }
        rawAlerts.clear();
    };

    for (;;)
    {
        switch (jsonsc.getnameid())
        {
        case name_id::u:
            if (jsonsc.enterarray())
            {
                for (;;)
                {
                    UserAlertPendingContact ul;
                    if (jsonsc.enterobject())
                    {
                        bool inobject = true;
                        while (inobject)
                        {
                            switch (jsonsc.getnameid())
                            {
                            case name_id::u:
                                ul.u = jsonsc.gethandle(MegaClient::USERHANDLE);
                                break;
                            case makeNameid("m"):
                                jsonsc.storeobject(&ul.m);
                                break;
                            case makeNameid("m2"):
                                if (jsonsc.enterarray())
                                {
                                    for (;;)
                                    {
                                        string s;
                                        if (jsonsc.storeobject(&s))
                                        {
                                            ul.m2.push_back(s);
                                        }
                                        else
                                        {
                                            break;
                                        }
                                    }
                                    jsonsc.leavearray();
                                }
                                break;
                            case makeNameid("n"):
                                jsonsc.storeobject(&ul.n);
                                break;
                            case EOO:
                                inobject = false;
                            }
                        }
                        jsonsc.leaveobject();
                        if (ul.u)
                        {
                            pendingContactUsers[ul.u] = ul;
                        }
                    }
                    else
                    {
                        break;
                    }
                }
                jsonsc.leavearray();
            }
            break;

        case makeNameid("lsn"):
            lsn = jsonsc.gethandle(8);
            break;

        case makeNameid("fsn"):
            fsn = jsonsc.gethandle(8);
            break;

        case makeNameid("ltd"): // last notifcation seen time delta (or 0)
            lastTimeDelta = jsonsc.getint();
            break;

        case EOO:
            addRawAlerts();

            for (Alerts::iterator i = alerts.begin(); i != alerts.end(); ++i)
            {
                UserAlert::Base* b = *i;
                if (b->email().empty() && b->user() != UNDEF)
                {
                    map<handle, UserAlertPendingContact>::iterator itContact =
                        pendingContactUsers.find(b->user());
                    if (itContact != pendingContactUsers.end())
                    {
                        b->setEmail(itContact->second.m);
                        if (b->email().empty() && !itContact->second.m2.empty())
                        {
                            b->setEmail(itContact->second.m2[0]);
                        }
                    }
                }
            }
            initscalerts();
            begincatchup = false;
            catchupdone = true;
            return true;

        case name_id::c: // notifications
            if (jsonsc.enterarray())
            {
                for (;;)
                {
                    if (jsonsc.enterobject())
                    {
                        UserAlertRaw un;
                        bool inobject = true;
                        while (inobject)
                        {
                            // 't' designates type - but it appears late in the packet
                            nameid nid = jsonsc.getnameid();
                            switch (nid)
                            {

                            case makeNameid("t"):
                                un.t = jsonsc.getnameid();
                                break;

                            case EOO:
                                inobject = false;
                                break;

                            default:
                                // gather up the fields to interpret later as we don't know what type some are
                                // until we get the 't' field which is late in the packet
                                jsonsc.storeobject(&un.fields[nid]);
                            }
                        }

                        if (!isUnwantedAlert(un.t, un.getint(name_id::c, -1)))
                        {
                            rawAlerts.push_back(std::move(un));
                        }
                        jsonsc.leaveobject();
                    }
                    else
                    {
                        break;
                    }
                }
                jsonsc.leavearray();
                break;
            }

            // fall through
        default:
            assert(false);
            if (!jsonsc.storeobject())
            {
                LOG_err << "Error parsing sc user alerts";
                // keep the alerts read before the error
                addRawAlerts();
                begincatchup = false;
                catchupdone = true;  // if we fail to get useralerts, continue anyway
                return true;
            }
        }
    }
}

void UserAlerts::acknowledgeAll()
{
    // notify the API.  Eg. on when user closes the useralerts list
    mc.queueCommand(new CommandSetLastAcknowledged(&mc));
}

void UserAlerts::acknowledgeAllSucceeded()
{
    for (auto& a : alerts)
    {
        if (!a->seen())
        {
            notifyAlert(a, true, mc.reqtag);
        }
    }
}

void UserAlerts::onAcknowledgeReceived()
{
    for (auto& a : alerts)
    {
        if (!a->seen())
        {
            notifyAlert(a, true, 0);
        }
    }
}

void UserAlerts::discardAll()
{
    useralertnotify.clear();
    for (auto* a: alerts)
    {
        a->setRemoved();
        mc.persistAlert(a);
        delete a;
    }

    alerts.clear();
    notedSharedNodes.clear();
    notedOwnNodes.clear();

    // deletedSharedNodesStash is kept so a d/t pair split by the toggle still matches

    if (begincatchup)
    {
        begincatchup = false;
        catchupdone = true;
    }
}

void UserAlerts::clear()
{
    useralertnotify.clear();

    for (Alerts::iterator i = alerts.begin(); i != alerts.end(); ++i)
    {
        delete *i;
    }
    alerts.clear();

    begincatchup = false;
    catchupdone = false;
    catchup_last_timestamp = 0;
    lsn = UNDEF;
    fsn = UNDEF;
    lastTimeDelta = 0;
    nextid = 0;
    mNodeHandleByPublicHandle.reset();
}

UserAlerts::~UserAlerts()
{
    clear();
}

bool UserAlerts::unserializeAlert(string* d, uint32_t dbid)
{
    nameid type = 0;
    CacheableReader r(*d);
    if (!r.unserializecompressedu64(type))
    {
        return false;
    }
    r.eraseused(*d);

    UserAlert::Base* a = nullptr;

    switch (type)
    {
    case name_id::ipc:
        a = UserAlert::IncomingPendingContact::unserialize(d, nextId());
        break;

    case name_id::c:
        a = UserAlert::ContactChange::unserialize(d, nextId());
        break;

    case name_id::upci:
        a = UserAlert::UpdatedPendingContactIncoming::unserialize(d, nextId());
        break;

    case name_id::upco:
        a = UserAlert::UpdatedPendingContactOutgoing::unserialize(d, nextId());
        break;

    case name_id::share:
        a = UserAlert::NewShare::unserialize(d, nextId());
        break;

    case name_id::dshare:
        a = UserAlert::DeletedShare::unserialize(d, nextId());
        break;

    case name_id::put:
        a = UserAlert::NewSharedNodes::unserialize(d, nextId());
        break;

    case name_id::d:
        a = UserAlert::RemovedSharedNode::unserialize(d, nextId());
        break;

    case name_id::u:
        a = UserAlert::UpdatedSharedNode::unserialize(d, nextId());
        break;

    case name_id::psts:
    case name_id::psts_v2:
        a = UserAlert::Payment::unserialize(d, nextId(), type);
        break;

    case name_id::pses:
        a = UserAlert::PaymentReminder::unserialize(d, nextId());
        break;

    case name_id::ph:
        a = UserAlert::Takedown::unserialize(d, nextId());
        break;

    case name_id::ass:
        a = UserAlert::SetTakedown::unserialize(d, nextId());
        break;

    case name_id::ls:
        a = UserAlert::LinkActivityStats::unserialize(d, nextId());
        break;

    case name_id::puu:
        a = UserAlert::PublicUpload::unserialize(d, nextId());
        break;

#ifdef ENABLE_CHAT
    case name_id::mcsmp:
        // this method disambiguates between NewScheduledMeeting and UpdatedScheduledMeeting
        a = UserAlert::ScheduledMeetingAlert::unserializeScheduledMeeting(d, nextId());
        assert(a);
        break;

    case name_id::mcsmr:
        a = UserAlert::DeletedScheduledMeeting::unserialize(d, nextId());
        break;
#endif
    }

    if (a)
    {
        a->dbid = dbid;
        add(a); // takes ownership of a
        return true;
    }

    return false;
}

void UserAlerts::initscalerts() // called after sc50 response has been received
{
    // Alerts are not critical. There is no need to break execution if db ops failed for some (rare) reason
    for (auto& a : alerts)
    {
        mc.persistAlert(a);
    }
}

void UserAlerts::purgescalerts() // called from MegaClient::notifypurge()
{
    if (!mc.userAlertsEnabled())
    {
        discardAll();
        return;
    }

    if (useralertnotify.empty())
    {
        return; // don't just loop `alerts` every time
    }
    assert(catchupdone);

    trimAlertsToMaxCount();

    // send notification for all current alerts, even if some overflowed already
    LOG_debug << "Notifying " << useralertnotify.size() << " user alerts";
    mc.app->useralerts_updated(&useralertnotify[0], (int)useralertnotify.size());

    for (auto a : useralertnotify)
    {
        mc.persistAlert(a); // persist to db (add/update/remove)

        if (a->removed())
        {
            auto it = find(alerts.begin(), alerts.end(), a);
            assert(it != alerts.end());
            alerts.erase(it);

            delete a;
        }
        else
        {
            a->notified = false;
        }
    }

    useralertnotify.clear();
}

void UserAlerts::trimAlertsToMaxCount()
{
    static constexpr size_t maxAlertCount = 200; // value mentioned in the requirements

    if (alerts.size() < maxAlertCount)  return;

    size_t kept = 0;
    for (auto& a : alerts)
    {
        if (a->removed())   continue; // it's going to be removed, don't take it into account

        if (kept < maxAlertCount)
        {
            ++kept;
        }
        else
        {
            a->setRemoved();
            notifyAlert(a, a->seen(), a->tag);
        }
    }
}

void UserAlerts::notifyAlert(UserAlert::Base *alert, bool seen, int tag)
{
    // skip notifications until up to date
    if (!catchupdone)   return;

    alert->setSeen(seen);
    alert->tag = tag;

    if (!alert->notified)
    {

        alert->notified = true;
        useralertnotify.push_back(alert);
    }
}
} // namespace
