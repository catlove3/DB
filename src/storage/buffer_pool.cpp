#include "db/storage/buffer_pool.h"
#include "db/common/types.h"
#include <algorithm>
#include <stdexcept>

namespace db
{

namespace {

std::size_t checked_frame_count(std::size_t count)
{
    if (count == 0 || count > invalid_frame_id)
        throw std::invalid_argument("invalid buffer pool frame count");
    return count;
}

}

bool page_key::operator==(const page_key & k)const noexcept
{
    return fid == k.fid && pid == k.pid;
}


std::size_t hash_page_key::operator()(const page_key & k)const noexcept
{
    uint64_t x = k.fid * 0x9e3779b97f4a7c15ULL;
    x ^= k.pid + 0x9e3779b97f4a7c15ULL + (x << 6) + (x >> 2);
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;

    return std::size_t(x);
}


void frame::reset()noexcept
{
    fid = 0;
    pid = 0;
    pin_count = 0;
    valid = false;
    dirty = false;
}

void frame::set(file_id f,page_id p,std::uint32_t pc,bool v,bool d)noexcept
{
    fid = f;
    pid = p;
    pin_count = pc;
    valid = v;
    dirty = d;
}


/*

Class: PAGE TABLE

Docs:
    Maps each page key (file_id, page_id) to its corresponding frame_id.
    Uses a hash table for efficient page lookup in the buffer pool.

Class Methods:
    page_table()                                  -> initialize an empty page table
    query(file_id fid, page_id pid)               -> return the corresponding frame_id;
                                                     invalid_frame_id if not found
    query(const page_key& pk)                     -> return the corresponding frame_id;
                                                     invalid_frame_id if not found
    contains(file_id fid, page_id pid)            -> whether the page exists in the table
    contains(const page_key& pk)                  -> whether the page exists in the table
    insert(file_id fid, page_id pid, frame_id frid)-> insert a page-to-frame mapping;
                                                     false if the page already exists
    insert(const page_key& pk, frame_id fid)      -> insert a page-to-frame mapping;
                                                     false if the page already exists
    erase(file_id fid, page_id pid)               -> remove the page mapping;
                                                     false if the page does not exist
    erase(const page_key& pk)                     -> remove the page mapping;
                                                     false if the page does not exist
    clear()                                       -> remove all page mappings
    empty()                                       -> whether the page table is empty
    size()                                        -> number of page mappings
    reserve(std::size_t cap)                      -> reserve buckets for at least cap elements

*/

page_table::page_table(){}

frame_id page_table::query(file_id fid,page_id pid)const
{
    return query({fid,pid});
}

frame_id page_table::query(const page_key & pk)const
{
    auto it = hash_table.find(pk);
    if(it == hash_table.end())return invalid_frame_id;
    return it->second;
}

bool page_table::contains(file_id fid,page_id pid)const
{
    return contains({fid,pid});
}

bool page_table::contains(const page_key & pk)const
{
    auto it = hash_table.find(pk);
    return it != hash_table.end();
}

bool page_table::insert(file_id fid,page_id pid,frame_id frid)
{
    return insert({fid,pid},frid);
}

bool page_table::insert(const page_key & pk,frame_id fid)
{
    return hash_table.emplace(pk, fid).second;
}


bool page_table::erase(file_id fid,page_id pid)
{
    return erase({fid,pid});
}


bool page_table::erase(const page_key & k)
{
    return hash_table.erase(k) != 0;
}


void page_table::clear()noexcept
{
    hash_table.clear();
}

bool page_table::empty()const noexcept
{
    return hash_table.empty();
}


std::size_t page_table::size()const noexcept
{
    return hash_table.size();
}

void page_table::reserve(std::size_t cap)
{
    hash_table.reserve(cap);
}



/*

Class: FREE LIST

Docs:
    Manages free frame IDs for allocation.

Class Methods:
    empty()                 -> whether the free list is empty
    size()                  -> number of available frames
    contains(frame_id fid)  -> whether the frame is free; false if OOR
    get_empty_frame()       -> allocate a free frame; invalid_frame_id if empty
    push(frame_id fid)      -> return a used frame; false if OOR or already free
    clear()                 -> restore every frame to the free list

*/

free_list::free_list(std::size_t cap):next(checked_frame_count(cap)),linked(cap,true),head(0),count(cap)
{
    for(std::size_t i = 0;i < cap - 1;++i)
        next[i] = i+1;
    next[cap-1] = invalid_frame_id;
}

bool free_list::empty()const noexcept
{
    return count == 0;
}

std::size_t free_list::size()const noexcept
{
    return count;
}


bool free_list::contains(frame_id fid)const noexcept
{
    if(fid >= next.size()) return false;

    return linked[fid];
}


frame_id free_list::get_empty_frame()noexcept
{
    if(head == invalid_frame_id)
    return head;

    frame_id x = head;
    linked[head] = false;
    head = next[head];
    --count;
    return x;
}

bool free_list::push(frame_id fid)noexcept
{
    if(fid >= next.size()) return false;
    if(linked[fid])return false;
    linked[fid] = true;
    next[fid] = head;
    head = fid;
    ++count;
    return true;
}

void free_list::clear()noexcept
{
    for(std::size_t i = 0;i < next.size();++i)
    {
        next[i] = i+1;
        linked[i] = true;
    }
    next[next.size()-1] = invalid_frame_id;

    head = 0;
    count = next.size();
}



/*

Class: _LIST

Docs:
    A fixed-capacity, array-based doubly linked list for an LRU cache.
    Stores frame IDs and does not own the frames themselves.

Class Methods:
    empty()                  -> Whether the list is empty.
    size()                   -> Number of frames currently in the list.
    contains(frame_id fid)   -> Whether the list contains this frame.
    push_front(frame_id id)  -> Insert a frame at the front if it is not
                                 already in the list.
    move_front(frame_id id)  -> Move an existing frame to the front.
    erase(frame_id fid)      -> Remove a frame from the list.
    pop_back()               -> Remove and return the last frame.
                                 Returns invalid_frame_id if the list is empty.
    clear()                  -> remove all entries
*/

_List::_List(std::size_t cap) : prev(std::vector<frame_id>(cap,invalid_frame_id)),
                                next(std::vector<frame_id>(cap,invalid_frame_id)),
                                linked(std::vector<bool>(cap,false)),
                                head(invalid_frame_id),
                                tail(invalid_frame_id),
                                count(0)
{

}

bool _List::empty()const noexcept
{
    return count == 0;
}

std::size_t _List::size()const noexcept
{
    return count;
}

bool _List::contains(frame_id fid)const noexcept
{
    if(fid >= next.size()) return false;
    return linked[fid];
}

bool _List::push_front(frame_id id)noexcept
{
    if(id >= next.size() || linked[id]) return false;

    prev[id] = invalid_frame_id;
    next[id] = head;
    if(head != invalid_frame_id)
    {
        next[id] = head;
        prev[head] = id;
        head = id;
    }
    else
    {
        head = id;
        tail = id;
    }
    ++count;
    linked[id] = true;
    return true;
}

bool _List::move_front(frame_id id)noexcept
{
    if(!contains(id)) return false;
    if(head == id) return true;
    return erase(id) && push_front(id);

}


bool _List::erase(frame_id fid)noexcept
{
    if(!contains(fid)) return false;


    uint8_t mask = (next[fid] != invalid_frame_id) | (prev[fid] != invalid_frame_id) << 1;
    switch(mask)
    {
    case 0b00:{
        head = invalid_frame_id;
        tail = invalid_frame_id;
    };break;
    case 0b01:{
        head = next[fid];
        prev[head] = invalid_frame_id;
        next[fid] = invalid_frame_id;
    };break;
    case 0b10:{
        tail = prev[fid];
        next[tail] = invalid_frame_id;
        prev[fid] = invalid_frame_id;
    };break;
    default:{
        frame_id _prev = prev[fid];
        frame_id _next = next[fid];
        next[_prev] = _next;
        prev[_next] = _prev;
        next[fid] = prev[fid] = invalid_frame_id;
    }
    }
    linked[fid] = false;
    --count;
    return true;
}

frame_id _List::pop_back()noexcept
{
    if(count == 0)return invalid_frame_id;
    frame_id popped = tail;
    erase(popped);
    return popped;
}


void _List::clear()noexcept
{
    head = tail = invalid_frame_id;
    count = 0;
    for(std::size_t i = 0;i < next.size();++i)
    {
        prev[i] = next[i] = invalid_frame_id;
        linked[i] = false;
    }
}






/*

Class: LRU LIST

Docs:
    A lightweight wrapper around _List for LRU cache management.
    Maintains access order and tracks pinned frames.
    The front stores the most recently accessed frame, while the
    back stores the least recently accessed frame.

Class Methods:
    empty()                    -> whether the list is empty
    size()                     -> number of frames currently in the list
    contains(frame_id fid)     -> whether the frame is in the list
    pin(frame_id fid)          -> mark the frame as pinned
    unpin(frame_id fid)        -> mark the frame as unpinned
    record_access(frame_id fid)-> move the frame to the front; false if OOR
    victim()                   -> remove and return the least recently used
                                  unpinned frame; invalid_frame_id if none
    clear()                    -> remove all entries and pin flags

*/



LRU_list::LRU_list(std::size_t cap):list(cap),_cap(cap),pinned(std::vector<bool>(cap,false))
{

}


bool LRU_list::empty()const noexcept
{
    return list.empty();
}

std::size_t LRU_list::size()const noexcept
{
    return list.size();
}

void LRU_list::pin(frame_id fid)noexcept
{
    if(fid >= _cap) return;
    if(!pinned[fid])pinned[fid] = true;
}

void LRU_list::unpin(frame_id fid)noexcept
{
    if(fid >= _cap) return;
    if(pinned[fid])pinned[fid] = false;
}

bool LRU_list::contains(frame_id fid)const noexcept
{
    return list.contains(fid);
}


frame_id LRU_list::victim(bool remove,frame_id fid)noexcept
{
    if(fid != invalid_frame_id)
    {
        if (!list.contains(fid) || pinned[fid])
            return invalid_frame_id;
        if (remove)
            list.erase(fid);
        return fid;
    }
    frame_id candidate = list.tail;
    while(candidate != invalid_frame_id)
    {
        if(!pinned[candidate])
            break;
        candidate = list.prev[candidate];
    }

    if(remove)
        list.erase(candidate);

    return candidate;
}


void LRU_list::clear()noexcept
{
    list.clear();
    for(std::size_t i = 0;i < pinned.size();++i)
        pinned[i] = false;
}

bool  LRU_list::record_access(frame_id fid)noexcept
{
    if (fid >= _cap)
        return false;

    if (list.contains(fid))
        return list.move_front(fid);

    return list.push_front(fid);
}






}
