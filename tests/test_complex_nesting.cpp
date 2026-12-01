// ============================================================================
// Probe: Complex Nesting Stress Test
// Purpose: Verify zero-boilerplate works in deeply nested, complex scenarios
// ============================================================================

#include <cstdio>
#include <cassert>
#include <cstring>
#include "../xbuffer.hpp"
#include "xbuffer_compactor.hpp"   // the tests' oracle (tests/support)

using namespace xbuffer;

// ============================================================================
// Complex Type Hierarchy — ALL pure aggregates, zero boilerplate
// ============================================================================

// Level 0: Leaf with string
struct Tag {
    int32_t id;
    XString label;
};

// Level 1: Has XVector of leaf
struct Skill {
    int32_t skill_id;
    XString name;
    XVector<int32_t> levels;       // primitive vector
    XVector<Tag> tags;             // vector of struct with string
};

// Level 2: Has XVector of Level 1
struct Character {
    int32_t char_id;
    XString name;
    float health;
    XVector<Skill> skills;         // vector of struct containing vectors
    XSet<int32_t> badges;
    XMap<int32_t, int32_t> stats;  // int->int map
};

// Level 3: Has XVector of Level 2 + XMap<XString, ...>
struct Guild {
    int32_t guild_id;
    XString guild_name;
    XVector<Character> members;    // vector of deeply nested structs
    XMap<XString, int32_t> ranks;  // string-keyed map
};

// Level 4: Root with XVector of Level 3
struct World {
    int32_t world_id;
    XString world_name;
    XVector<Guild> guilds;
    XSet<int32_t> active_worlds;
};

// ============================================================================
// Struct with only containers (no POD at all)
// ============================================================================
struct ContainerOnly {
    XString name;
    XVector<int32_t> data;
    XSet<int32_t> unique_ids;
};

// ============================================================================
// Struct with only POD (trivially copyable edge case check)
// ============================================================================
struct PodOnly {
    int32_t a;
    int32_t b;
    float c;
    double d;
    char e;
    bool f;
};

// ============================================================================
// Struct with many members (field count stress)
// ============================================================================
struct ManyFields {
    int32_t f1;
    int32_t f2;
    int32_t f3;
    int32_t f4;
    int32_t f5;
    int32_t f6;
    int32_t f7;
    int32_t f8;
    XString s1;
    XString s2;
    XVector<int32_t> v1;
    XVector<int32_t> v2;
    XSet<int32_t> set1;
    XMap<int32_t, int32_t> map1;
};
XBUFFER_RECORD_DERIVED(Tag, (), id, label)
XBUFFER_RECORD_DERIVED(Skill, (), skill_id, name, levels, tags)
XBUFFER_RECORD_DERIVED(Character, (), char_id, name, health, skills, badges, stats)
XBUFFER_RECORD_DERIVED(Guild, (), guild_id, guild_name, members, ranks)
XBUFFER_RECORD_DERIVED(World, (), world_id, world_name, guilds, active_worlds)
XBUFFER_RECORD_DERIVED(ContainerOnly, (), name, data, unique_ids)
XBUFFER_RECORD_DERIVED(PodOnly, (), a, b, c, d, e, f)

// ============================================================================
// Tests
// ============================================================================

bool test_deep_nesting() {
    fprintf(stderr, "\n[TEST] 4-level deep nesting: World > Guild > Character > Skill > Tag\n");

    XUntypedBuffer xbuf(1024 * 512);  // 512KB for deep nesting (generous for Linux overhead)
    auto* world = xbuf.make<World>();
    world->world_id = 1;
    world->world_name = "Azeroth";
    world->active_worlds.insert(1);
    world->active_worlds.insert(2);

    // Create 3 guilds
    for (int g = 0; g < 3; g++) {
        world->guilds.emplace_back();
        auto& guild = world->guilds.back();
        guild.guild_id = g + 1;
        std::string gname = "Guild_" + std::to_string(g);
        guild.guild_name = gname.c_str();
        guild.ranks["Leader"] = 1;
        guild.ranks["Officer"] = 2;

        // Each guild has 4 characters
        for (int c = 0; c < 4; c++) {
            guild.members.emplace_back();
            auto& ch = guild.members.back();
            ch.char_id = g * 100 + c;
            std::string cname = "Char_" + std::to_string(g) + "_" + std::to_string(c);
            ch.name = cname.c_str();
            ch.health = 100.0f - c * 5.0f;
            ch.badges.insert(c * 10);
            ch.badges.insert(c * 10 + 1);
            ch.stats[1] = 50 + c;  // strength
            ch.stats[2] = 30 + c;  // agility

            // Each character has 3 skills
            for (int s = 0; s < 3; s++) {
                ch.skills.emplace_back();
                auto& skill = ch.skills.back();
                skill.skill_id = g * 1000 + c * 100 + s;
                std::string sname = "Skill_" + std::to_string(s);
                skill.name = sname.c_str();
                skill.levels.push_back(1);
                skill.levels.push_back(5);
                skill.levels.push_back(10);

                // Each skill has 2 tags
                for (int t = 0; t < 2; t++) {
                    skill.tags.emplace_back();
                    auto& tag = skill.tags.back();
                    tag.id = t;
                    std::string tname = (t == 0) ? "offensive" : "defensive";
                    tag.label = tname.c_str();
                }
            }
        }
    }

    // Verify structure
    assert(world->guilds.size() == 3);
    assert(world->guilds[0].guild_name == "Guild_0");
    assert(world->guilds[1].members.size() == 4);
    assert(world->guilds[2].members[3].char_id == 203);
    assert(world->guilds[0].members[0].skills.size() == 3);
    assert(world->guilds[1].members[2].skills[1].levels.size() == 3);
    assert(world->guilds[0].members[0].skills[0].tags.size() == 2);
    assert(world->guilds[0].members[0].skills[0].tags[1].label == "defensive");
    assert(world->guilds[2].ranks.size() == 2);
    assert(world->active_worlds.size() == 2);

    fprintf(stderr, "  Structure verified (3 guilds × 4 chars × 3 skills × 2 tags) [OK]\n");

    // Persistence test
    auto saved = xbuf.save();
    auto loaded = XUntypedBuffer::load_unverified(saved);
    auto& w = loaded.unsafe_root<World>();

    assert(w.world_name == "Azeroth");
    assert(w.guilds.size() == 3);
    assert(w.guilds[1].guild_name == "Guild_1");
    assert(w.guilds[0].members[2].name == "Char_0_2");
    assert(w.guilds[2].members[1].skills[2].name == "Skill_2");
    assert(w.guilds[1].members[3].skills[0].tags[0].label == "offensive");
    assert(w.guilds[0].members[0].health == 100.0f);
    assert(w.guilds[0].members[0].badges.size() == 2);
    assert(w.guilds[0].members[0].stats[1] == 50);

    fprintf(stderr, "  Persistence round-trip verified [OK]\n");
    return true;
}

bool test_vector_realloc_deep() {
    fprintf(stderr, "\n[TEST] Heavy reallocation with nested structs\n");

    XUntypedBuffer xbuf(1024 * 512);  // 512KB
    auto* world = xbuf.make<World>();
    world->world_id = 42;
    world->world_name = "StressWorld";

    // Single guild, push many characters to trigger reallocations
    world->guilds.emplace_back();
    auto& guild = world->guilds[0];
    guild.guild_id = 1;
    guild.guild_name = "StressGuild";

    for (int i = 0; i < 50; i++) {
        guild.members.emplace_back();
        auto& ch = guild.members.back();
        ch.char_id = i;
        std::string name = "Warrior_" + std::to_string(i);
        ch.name = name.c_str();
        ch.health = 100.0f;

        // Each character gets skills (triggers nested realloc)
        for (int s = 0; s < 5; s++) {
            ch.skills.emplace_back();
            auto& skill = ch.skills.back();
            skill.skill_id = i * 100 + s;
            std::string sn = "S" + std::to_string(s);
            skill.name = sn.c_str();
            for (int l = 0; l < 3; l++) {
                skill.levels.push_back(l + 1);
            }
            // Add tags
            skill.tags.emplace_back();
            skill.tags.back().id = 0;
            skill.tags.back().label = "tag";
        }
    }

    // Verify ALL 50 characters survived reallocation
    assert(guild.members.size() == 50);
    for (int i = 0; i < 50; i++) {
        std::string expected = "Warrior_" + std::to_string(i);
        assert(guild.members[i].name == expected.c_str());
        assert(guild.members[i].char_id == i);
        assert(guild.members[i].skills.size() == 5);
        assert(guild.members[i].skills[0].levels.size() == 3);
        assert(guild.members[i].skills[0].tags.size() == 1);
        assert(guild.members[i].skills[0].tags[0].label == "tag");
    }

    fprintf(stderr, "  50 characters × 5 skills, all survived realloc [OK]\n");
    return true;
}

bool test_compaction_deep() {
    fprintf(stderr, "\n[TEST] Compaction of deeply nested pure aggregates\n");

    XUntypedBuffer xbuf(1024 * 64);
    auto* world = xbuf.make<World>();
    world->world_id = 7;
    world->world_name = "CompactWorld";

    world->guilds.emplace_back();
    auto& guild = world->guilds[0];
    guild.guild_id = 1;
    guild.guild_name = "TestGuild";
    guild.ranks["Leader"] = 1;

    for (int i = 0; i < 10; i++) {
        guild.members.emplace_back();
        guild.members.back().char_id = i;
        std::string n = "C" + std::to_string(i);
        guild.members.back().name = n.c_str();
        guild.members.back().skills.emplace_back();
        guild.members.back().skills[0].skill_id = i;
        guild.members.back().skills[0].name = "BasicAttack";
        guild.members.back().skills[0].levels.push_back(1);
    }

    // Create fragmentation
    guild.members.pop_back();
    guild.members.pop_back();
    guild.members.pop_back();

    auto before = xbuf.stats();

    // Compact
    XUntypedBuffer compacted = XCompactor::compact<World>(xbuf);
    auto after = compacted.stats();

    assert(after.total_size <= before.total_size);

    auto& w = compacted.root<World>();
    assert(w.world_name == "CompactWorld");
    assert(w.guilds.size() == 1);
    assert(w.guilds[0].members.size() == 7);
    assert(w.guilds[0].members[0].name == "C0");
    assert(w.guilds[0].members[6].name == "C6");
    assert(w.guilds[0].members[0].skills[0].name == "BasicAttack");
    assert(w.guilds[0].ranks.size() == 1);

    fprintf(stderr, "  Compacted %zu → %zu bytes, data verified [OK]\n",
            before.total_size, after.total_size);
    return true;
}

bool test_container_only_struct() {
    fprintf(stderr, "\n[TEST] Struct with only container members (no POD)\n");

    XUntypedBuffer xbuf(8192);
    auto* root = xbuf.make<ContainerOnly>();
    root->name = "ContainerStruct";
    root->data.push_back(1);
    root->data.push_back(2);
    root->data.push_back(3);
    root->unique_ids.insert(100);
    root->unique_ids.insert(200);

    assert(root->name == "ContainerStruct");
    assert(root->data.size() == 3);
    assert(root->unique_ids.size() == 2);

    auto saved = xbuf.save();
    auto loaded = XUntypedBuffer::load_unverified(saved);
    auto& l = loaded.unsafe_root<ContainerOnly>();
    assert(l.name == "ContainerStruct");
    assert(l.data[2] == 3);
    assert(l.unique_ids.size() == 2);

    fprintf(stderr, "  ContainerOnly struct + persistence [OK]\n");
    return true;
}

bool test_pod_only_struct() {
    fprintf(stderr, "\n[TEST] Struct with only POD members (trivially copyable)\n");

    XUntypedBuffer xbuf(4096);
    auto* p = xbuf.make<PodOnly>();
    p->a = 1; p->b = 2; p->c = 3.14f; p->d = 2.718; p->e = 'X'; p->f = true;

    auto saved = xbuf.save();
    auto loaded = XUntypedBuffer::load_unverified(saved);
    auto& l = loaded.unsafe_root<PodOnly>();
    assert(l.a == 1 && l.b == 2);
    assert(l.c == 3.14f && l.d == 2.718);
    assert(l.e == 'X' && l.f == true);

    fprintf(stderr, "  PodOnly struct + persistence [OK]\n");
    return true;
}

// test_many_fields removed: covered by test_field_limit_fix.cpp

// A root that holds a vector of ContainerOnly
struct ContainerOnlyRoot {
    XVector<ContainerOnly> items;
};
XBUFFER_RECORD_DERIVED(ContainerOnlyRoot, (), items)

bool test_vector_of_container_only() {
    fprintf(stderr, "\n[TEST] XVector<ContainerOnly> — struct with no POD as element\n");

    XUntypedBuffer xbuf(32768);

    auto* r = xbuf.make<ContainerOnlyRoot>();

    for (int i = 0; i < 20; i++) {
        r->items.emplace_back();
        auto& item = r->items.back();
        std::string n = "Item_" + std::to_string(i);
        item.name = n.c_str();
        for (int j = 0; j < i + 1; j++) {
            item.data.push_back(j * 10);
        }
        item.unique_ids.insert(i);
    }

    assert(r->items.size() == 20);
    for (int i = 0; i < 20; i++) {
        std::string expected = "Item_" + std::to_string(i);
        assert(r->items[i].name == expected.c_str());
        assert(r->items[i].data.size() == static_cast<size_t>(i + 1));
        assert(r->items[i].unique_ids.size() == 1);
    }

    fprintf(stderr, "  20 ContainerOnly elements with realloc [OK]\n");
    return true;
}

bool test_proxy_deep_nesting() {
    fprintf(stderr, "\n[TEST] Root proxy with deep nesting + grow()\n");

    XUntypedBuffer xbuf(65536);
    (void)xbuf.make<World>();
    auto h = xbuf.ref<World>();
    h.get_ptr()->world_id = 99;
    h.get_ptr()->world_name = "HandleWorld";

    h.get_ptr()->guilds.emplace_back();
    h.get_ptr()->guilds[0].guild_id = 1;
    h.get_ptr()->guilds[0].guild_name = "HandleGuild";
    h.get_ptr()->guilds[0].members.emplace_back();
    h.get_ptr()->guilds[0].members[0].char_id = 42;
    h.get_ptr()->guilds[0].members[0].name = "HandleHero";
    h.get_ptr()->guilds[0].members[0].skills.emplace_back();
    h.get_ptr()->guilds[0].members[0].skills[0].name = "Fireball";

    // Grow buffer — all raw pointers invalidated
    xbuf.grow(65536);

    // The proxy re-resolves the root
    assert(h.get_ptr()->world_name == "HandleWorld");
    assert(h.get_ptr()->guilds[0].guild_name == "HandleGuild");
    assert(h.get_ptr()->guilds[0].members[0].name == "HandleHero");
    assert(h.get_ptr()->guilds[0].members[0].skills[0].name == "Fireball");

    fprintf(stderr, "  Root proxy + grow() on 4-level nesting [OK]\n");
    return true;
}

// ============================================================================
// Direct composite member (not inside a container) — exercises the composite
// recursion branch in reflect_init_nth / reflect_transfer_init_nth.
// ============================================================================

struct Address {
    XString city;
    XString street;
};

struct ContactInfo {
    Address home;       // composite member with containers — NOT in XVector
    Address work;       // second composite member
    int32_t zip_code;
};

struct PersonRecord {
    int32_t id;
    XString name;
    ContactInfo contact;   // nested two levels deep
    XVector<int32_t> tags;
};
XBUFFER_RECORD_DERIVED(Address, (), city, street)
XBUFFER_RECORD_DERIVED(ContactInfo, (), home, work, zip_code)
XBUFFER_RECORD_DERIVED(PersonRecord, (), id, name, contact, tags)

bool test_direct_composite_member() {
    fprintf(stderr, "\n[TEST] Direct composite struct member (Address inside ContactInfo inside PersonRecord)\n");

    XUntypedBuffer xbuf(16384);
    auto* p = xbuf.make<PersonRecord>();

    // Write through nested composite members
    p->id = 1;
    p->name = "Alice";
    p->contact.home.city = "Seattle";
    p->contact.home.street = "1st Ave";
    p->contact.work.city = "Portland";
    p->contact.work.street = "2nd Blvd";
    p->contact.zip_code = 98101;
    p->tags.push_back(10);
    p->tags.push_back(20);

    // Verify
    assert(p->id == 1);
    assert(p->name == "Alice");
    assert(p->contact.home.city == "Seattle");
    assert(p->contact.home.street == "1st Ave");
    assert(p->contact.work.city == "Portland");
    assert(p->contact.work.street == "2nd Blvd");
    assert(p->contact.zip_code == 98101);
    assert(p->tags.size() == 2);

    fprintf(stderr, "  Direct composite make + write [OK]\n");

    // Persistence round-trip
    auto saved = xbuf.save();
    auto loaded = XUntypedBuffer::load_unverified(saved);
    auto& l = loaded.unsafe_root<PersonRecord>();

    assert(l.id == 1);
    assert(l.name == "Alice");
    assert(l.contact.home.city == "Seattle");
    assert(l.contact.home.street == "1st Ave");
    assert(l.contact.work.city == "Portland");
    assert(l.contact.work.street == "2nd Blvd");
    assert(l.contact.zip_code == 98101);
    assert(l.tags.size() == 2);

    fprintf(stderr, "  Persistence round-trip [OK]\n");

    // Compaction
    XUntypedBuffer compacted = XCompactor::compact<PersonRecord>(xbuf);
    auto& c = compacted.root<PersonRecord>();

    assert(c.name == "Alice");
    assert(c.contact.home.city == "Seattle");
    assert(c.contact.work.street == "2nd Blvd");
    assert(c.tags.size() == 2);

    fprintf(stderr, "  Compaction [OK]\n");
    return true;
}

struct PersonDirectory {
    XVector<PersonRecord> people;
};
XBUFFER_RECORD_DERIVED(PersonDirectory, (), people)

bool test_vector_of_direct_composite() {
    fprintf(stderr, "\n[TEST] XVector<PersonRecord> — composite member inside container element\n");

    XUntypedBuffer xbuf(65536);

    auto* dir = xbuf.make<PersonDirectory>();

    for (int i = 0; i < 20; i++) {
        dir->people.emplace_back();
        auto& p = dir->people.back();
        p.id = i;
        std::string n = "Person_" + std::to_string(i);
        p.name = n.c_str();
        p.contact.home.city = "City";
        p.contact.home.street = "Street";
        p.contact.work.city = "WorkCity";
        p.contact.work.street = "WorkStreet";
        p.contact.zip_code = 10000 + i;
        p.tags.push_back(i);
    }

    // Verify all survived reallocation
    assert(dir->people.size() == 20);
    for (int i = 0; i < 20; i++) {
        std::string expected = "Person_" + std::to_string(i);
        assert(dir->people[i].name == expected.c_str());
        assert(dir->people[i].contact.home.city == "City");
        assert(dir->people[i].contact.work.street == "WorkStreet");
        assert(dir->people[i].contact.zip_code == 10000 + i);
        assert(dir->people[i].tags.size() == 1);
    }

    fprintf(stderr, "  20 PersonRecord elements with realloc [OK]\n");
    return true;
}

// ============================================================================
// Main
// ============================================================================

int main() {
    fprintf(stderr, "===================================================\n");
    fprintf(stderr, "  Complex Nesting Stress Test\n");
    fprintf(stderr, "===================================================\n");

    bool all_pass = true;
    auto run = [&](const char* name, auto fn) {
        try {
            if (!fn()) { all_pass = false; fprintf(stderr, "  [FAIL] %s\n", name); }
        } catch (const std::exception& e) {
            fprintf(stderr, "  [FAIL] %s: %s\n", name, e.what());
            all_pass = false;
        }
    };

    run("deep_nesting", test_deep_nesting);
    run("vector_realloc_deep", test_vector_realloc_deep);
    run("compaction_deep", test_compaction_deep);
    run("container_only", test_container_only_struct);
    run("pod_only", test_pod_only_struct);
    run("vector_of_container_only", test_vector_of_container_only);
    run("proxy_deep", test_proxy_deep_nesting);
    run("direct_composite_member", test_direct_composite_member);
    run("vector_of_direct_composite", test_vector_of_direct_composite);

    fprintf(stderr, "\n===================================================\n");
    if (all_pass) {
        fprintf(stderr, "  ALL COMPLEX NESTING TESTS PASSED\n");
    } else {
        fprintf(stderr, "  SOME TESTS FAILED\n");
    }
    fprintf(stderr, "===================================================\n");

    return all_pass ? 0 : 1;
}
