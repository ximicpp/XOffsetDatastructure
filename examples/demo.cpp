// ============================================================================
// XBuffer - Comprehensive Demo (C++26 Reflection Version)
// Purpose: Showcase the main features and C++26 reflection capabilities
// ============================================================================

#include <iostream>
#include <iomanip>
#include <string>
#include <vector>
#include <cassert>
// Conditional chrono include to avoid Clang-14 + libstdc++-14 conflicts
#if !defined(__clang__) || __clang_major__ >= 15
#include <chrono>
#define HAS_CHRONO 1
#else
#define HAS_CHRONO 0
#endif
#include "../xbuffer.hpp"
#include <boost/typelayout.hpp>
#include "game_data.hpp"

using namespace xbuffer;

XBUFFER_REGISTER_SCHEMA_NAME(GameData, "example.GameData")

// ============================================================================
// Demo Utilities
// ============================================================================

void print_section(const std::string& title) {
    std::cout << "\n";
    std::cout << "+"; 
    for (int i = 0; i < 68; i++) std::cout << "=";
    std::cout << "+\n";
    std::cout << "| " << std::left << std::setw(66) << title << " |\n";
    std::cout << "+";
    for (int i = 0; i < 68; i++) std::cout << "=";
    std::cout << "+\n";
}

void print_subsection(const std::string& title) {
    std::cout << "\n+- " << title << "\n";
}

void print_check(const std::string& msg) {
    std::cout << "  [OK] " << msg << "\n";
}

void print_info(const std::string& key, const std::string& value) {
    std::cout << "  " << std::left << std::setw(20) << key << ": " << value << "\n";
}

// ============================================================================
// Demo 1: Basic Usage
// ============================================================================

void demo_basic_usage() {
    print_section("1. Basic Usage - Creating and Accessing Data");
    
    // Create buffer
    print_subsection("Creating XBuffer<GameData> with 4KB");
    auto buffer = XBuffer<GameData>::create(4096);
    print_check("Buffer created with a GameData root");
    
    // Write the game data in a pin scope: plain references at plain speed.
    // expected_growth makes room first, so the batch below needs no move.
    print_subsection("Creating Game Data");
    buffer.edit([](GameData& game) {
        game.player_name = "Hero";
        game.player_id = 12345;
        game.level = 42;
        game.health = 100.0f;
        
        // Add items — reflection auto-injects allocator for each member
        for (int i = 0; i < 5; i++) {
            game.items.emplace_back();
            auto& item = game.items.back();
            item.item_id = i + 1;
            item.item_type = i % 3;  // 0=Potion, 1=Weapon, 2=Armor
            item.quantity = (i + 1) * 10;
            std::string item_name = "Potion " + std::to_string(i+1);
            item.name = item_name.c_str();
        }
        
        // Add achievements (using integers)
        std::vector<int> achievements = {1, 5, 10, 25, 50, 100};  // Achievement IDs
        for (int ach_id : achievements) {
            game.achievements.insert(ach_id);
        }
        
        // Add quest progress — string keys auto-constructed via wrapper operator[]
        game.quest_progress["Main Quest"] = 75;
        game.quest_progress["Side Quest A"] = 100;
        game.quest_progress["Side Quest B"] = 50;
    }, 4096);
    if (!buffer.ok()) throw XBadAlloc();
    
    buffer.read([](const GameData& game) {
        print_check("Player created: " + std::string(game.player_name.c_str()));
        print_info("Player ID", std::to_string(game.player_id));
        print_info("Level", std::to_string(game.level));
        print_info("Health", std::to_string(game.health));
        
        print_subsection("Adding Items to Inventory");
        print_check("Added " + std::to_string(game.items.size()) + " items");
        
        print_subsection("Unlocking Achievements");
        print_check("Unlocked " + std::to_string(game.achievements.size()) + " achievements");
        
        print_subsection("Quest Progress");
        print_check("Tracking " + std::to_string(game.quest_progress.size()) + " quests");
        
        // Display inventory
        print_subsection("Inventory Details");
        const char* item_types[] = {"Potion", "Weapon", "Armor"};
        for (size_t i = 0; i < game.items.size(); i++) {
            const auto& item = game.items[i];
            std::cout << "  [" << item.item_id << "] " 
                      << std::left << std::setw(15) << item.name.c_str()
                      << " x" << std::setw(3) << item.quantity
                      << " (Type: " << item_types[item.item_type] << ")\n";
        }
    });
}

// ============================================================================
// Demo 2: Memory Management
// ============================================================================

void demo_memory_management() {
    print_section("2. Memory Management - Buffer Operations");
    
    print_subsection("Initial Buffer");
    // Pinned (VM) storage: grow() keeps the root address. A default small
    // buffer starts on a movable slot, where grow() may move it.
    auto xbuf = XBuffer<GameData>::create(1024, maximum_capacity(64 * 1024 * 1024)
        .with_storage(XStorage::Pinned));
    print_info("Logical Size", std::to_string(xbuf.get_size()) + " bytes");
    print_info("Address Stable", xbuf.address_stable() ? "yes" : "no");
    
    print_subsection("Adding Data");
    // Pinned storage never moves, so a plain reference stays valid.
    GameData* game = &xbuf.plain_root();
    game->player_name = "TestPlayer";
    // The allocator exposes the logical extent, so grow before this batch.
    if (!xbuf.grow(8192)) throw XBadAlloc();
    for (int i = 0; i < 100; i++) {
        game->achievements.insert(i);  // Add achievement IDs
    }
    print_info("After Adding Data", std::to_string(xbuf.get_size()) + " bytes logical");
    
    // VM growth preserves the arena base and this independently allocated root.
    // Container reserve/insert/erase may still invalidate element pointers.
    print_subsection("Growing Buffer (Stable Root Address)");
    const auto* root_before_grow = game;
    if (!xbuf.grow(4096)) throw XBadAlloc();
    assert(game == root_before_grow && game == &xbuf.plain_root());
    print_check("Root pointer preserved after grow()");
    print_info("New Logical Size", std::to_string(xbuf.get_size()) + " bytes");
    print_check("Buffer grown successfully");
    
    print_subsection("Shrinking to Fit");
    xbuf.shrink_to_fit();
    // Logical shrink retains the reservation and enabled pages.
    assert(game == &xbuf.plain_root());
    print_info("After Shrink", std::to_string(xbuf.get_size()) + " bytes");
    print_check("Logical payload trimmed; enabled pages retained");
    
    // ── The root() proxy: safe access on storage that moves ──
    // root() returns an XRef<GameData>: it remembers the buffer and the
    // root's offset, and stays valid when grow() or shrink_to_fit() moves
    // the payload. Without field lists (this demo uses C++26 reflection
    // only) a field is reached with field<&GameData::member>().
    print_subsection("root() Proxy - Safe Access When the Buffer Moves");
    
    auto pbuf = XBuffer<GameData>::create(2048);
    auto player = pbuf.root();
    player.field<&GameData::player_name>() = "ProxyHero";
    player.field<&GameData::level>() = 77;
    print_check("Proxy written, level = " + std::to_string(player.field<&GameData::level>().get()));
    
    // pbuf is on a movable slot: grow() may move it, and the proxy re-resolves.
    if (!pbuf.grow(4096)) throw XBadAlloc();
    assert(player.field<&GameData::level>().get() == 77);
    print_info("After grow()", std::string("level = ") + std::to_string(player.field<&GameData::level>().get()));
    print_check("Proxy followed the root through grow()");
    
    // The proxy also follows the root through a shrink.
    pbuf.shrink_to_fit();
    const bool same_name = pbuf.read([](const GameData& g) {
        return std::string(g.player_name.c_str()) == "ProxyHero";
    });
    assert(same_name && player.field<&GameData::level>().get() == 77);
    print_info("After shrink()", std::string("level = ") + std::to_string(player.field<&GameData::level>().get()));
    print_check("Proxy survived shrink_to_fit()");
}

// ============================================================================
// Demo 3: Serialization
// ============================================================================

void demo_serialization() {
    print_section("3. Serialization - Save and Load");
    
    print_subsection("Creating Source Data");
    auto src_buf = XBuffer<GameData>::create(2048);
    src_buf.edit([](GameData& src_game) {
        src_game.player_name = "SavedHero";
        src_game.player_id = 99999;
        src_game.level = 99;
        src_game.health = 100.0f;
    });
    
    print_check("Created game state");
    src_buf.read([](const GameData& src_game) {
        print_info("Player", std::string(src_game.player_name.c_str()));
        print_info("Player ID", std::to_string(src_game.player_id));
        print_info("Level", std::to_string(src_game.level));
    });
    
    print_subsection("Serializing to Binary");
    std::string binary_data = src_buf.save_verified();
    print_check("Serialized to " + std::to_string(binary_data.size()) + " bytes");
    
    print_subsection("Deserializing from Binary");
    // load() checks the whole wire and throws on a bad one; try_load()
    // returns the failure instead.
    auto dst_buf = XBuffer<GameData>::load(binary_data);
    
    if (dst_buf.has_root()) {
        print_check("Deserialization successful!");
        const bool integrity_ok = dst_buf.read([](const GameData& dst_game) {
            print_info("Player", std::string(dst_game.player_name.c_str()));
            print_info("Player ID", std::to_string(dst_game.player_id));
            print_info("Level", std::to_string(dst_game.level));
            
            // Verify integrity
            return std::string(dst_game.player_name.c_str()) == "SavedHero" &&
                   dst_game.player_id == 99999 &&
                   dst_game.level == 99;
        });
        
        if (integrity_ok) {
            print_check("Data integrity verified");
        }
    } else {
        std::cout << "  [FAIL] Deserialization failed\n";
    }
}

// ============================================================================
// Demo 4: C++26 Reflection Type Signatures
// ============================================================================

void demo_type_signatures() {
    print_section("4. C++26 Reflection - Type Signature System");
    
    print_subsection("Reflection Capability");
    
    std::cout << "  Status: [OK] C++26 Reflection ENABLED\n\n";
    
    print_info("Feature Macro", "__cpp_reflection >= 202306L");
    print_info("Implementation", "std::meta namespace");
    print_info("Key Operations", "members_of, offset_of, type_of");
    
    print_subsection("Type Signature Display (via boost::typelayout)");
    
    // Display Item definition signature
    constexpr auto item_sig = boost::typelayout::get_layout_signature<Item>();
    std::cout << "  Item (definition):\n    " << item_sig.value << "\n\n";
    
    // Display GameData definition signature
    constexpr auto game_sig = boost::typelayout::get_layout_signature<GameData>();
    std::cout << "  GameData (definition):\n    " << game_sig.value << "\n";
    
    print_subsection("Key Advantages over Boost.PFR (next_practical)");
    print_check("No code generation required");
    print_check("No separate ReflectionHint types");
    print_check("Direct type introspection with constructors");
    print_check("Compiler-provided offset accuracy");
    print_check("std::meta::members_of - iterate fields at compile-time");
    print_check("std::meta::offset_of - direct offset access");
    print_check("template for - compile-time member iteration");
    
    print_subsection("Compile-Time Safety");
    print_check("Binary compatibility across compilations");
    print_check("Automatic verification (no manual checks)");
    print_check("Prevents data corruption from layout changes");
    print_check("Type-safe offset calculations");
}

// ============================================================================
// Demo 5: Compact Wires and Relayout
// ============================================================================

void demo_compaction() {
    print_section("5. Compact Wires and Relayout");
    
    print_subsection("Creating Fragmented Buffer");
    auto xbuf = XBuffer<GameData>::create(8192);  // 8KB buffer
    
    xbuf.edit([](GameData& game) {
        game.player_name = "FragmentedHero";
        game.player_id = 77777;
        game.level = 50;
        game.health = 85.5f;
        
        // Add items — reflection auto-injects allocator
        for (int i = 0; i < 20; i++) {
            game.items.emplace_back();
            auto& item = game.items.back();
            item.item_id = i;
            item.item_type = i % 3;
            item.quantity = i * 5;
            std::string item_name = "Item_" + std::to_string(i);
            item.name = item_name.c_str();
        }
        
        // Add achievements
        for (int i = 0; i < 50; i++) {
            game.achievements.insert(i);
        }
    }, 8192);
    if (!xbuf.ok()) throw XBadAlloc();
    print_info("Logical Size", std::to_string(xbuf.get_size()) + " bytes");
    
    print_subsection("Creating Fragmentation");
    // Remove some items to create holes
    xbuf.edit([](GameData& game) {
        game.items.pop_back();
        game.items.pop_back();
        game.items.pop_back();
    });
    print_check("Buffer now holds freed blocks");
    
    print_subsection("A Compact Wire: save_compact()");
    // save_verified() copies the arena as it is; save_compact() writes the
    // live objects only, so a fragmented buffer sends fewer bytes.
    const std::string verbatim = xbuf.save_verified();
    const std::string compact = xbuf.save_compact();
    print_info("save_verified()", std::to_string(verbatim.size()) + " bytes");
    print_info("save_compact()", std::to_string(compact.size()) + " bytes");
    
    print_subsection("Relayout in Place: relayout()");
    // relayout() rewrites the content into a dense layout in this buffer;
    // the root() proxy and the content stay the same.
    const auto size_before = xbuf.get_size();
    if (!xbuf.relayout()) throw XBadAlloc();
    print_info("Before relayout()", std::to_string(size_before) + " bytes logical");
    print_info("After relayout()", std::to_string(xbuf.get_size()) + " bytes logical");
    print_info("save_verified() now", std::to_string(xbuf.save_verified().size()) + " bytes");
    print_check("Buffer relaid out successfully!");
    
    print_subsection("Data Integrity Verification");
    auto received = XBuffer<GameData>::load(compact);
    const auto check = [](const GameData& game) {
        return std::string(game.player_name.c_str()) == "FragmentedHero" &&
               game.player_id == 77777 &&
               game.level == 50 &&
               game.items.size() == 17 &&  // 20 - 3 removed
               game.achievements.size() == 50;
    };
    if (xbuf.read(check) && received.read(check)) {
        print_check("All data verified after relayout and after a compact round trip");
        received.read([](const GameData& game) {
            print_info("Player Name", std::string(game.player_name.c_str()));
            print_info("Items Count", std::to_string(game.items.size()));
            print_info("Achievements", std::to_string(game.achievements.size()));
        });
    } else {
        std::cout << "  [FAIL] Data integrity check failed\n";
    }
    
    print_subsection("How It Works (C++26 Reflection)");
    print_check("std::meta::members_of - Iterate all fields at compile-time");
    print_check("std::meta::type_of - Detect field types (POD, containers, nested)");
    print_check("Automatic recursive copy - No manual migrate() needed");
    print_check("Type-safe - Compiler ensures correctness");
    print_check("Zero runtime discovery - All done at compile-time");
}

// ============================================================================
// Demo 6: Performance Insights
// ============================================================================

void demo_performance() {
    print_section("6. Performance Characteristics");
    
    print_subsection("Container Growth Strategy");
    print_info("Growth Factor", "1.1x (10% incremental)");
    print_info("Benefit", "Reduced memory overhead");
    print_info("Trade-off", "More frequent reallocations");
    
    print_subsection("Memory Layout");
    print_info("Allocator", "Sequential-fit (fast)");
    print_info("Alignment", "8-byte (BASIC_ALIGNMENT)");
    print_info("Pointers", "Relative offsets; stable arena base");
    
    print_subsection("Platform Requirements");
    print_info("Architecture", "64-bit only");
    print_info("Byte Order", "Little-endian");
    print_info("Compatibility", "x86-64, ARM64");
    
    print_subsection("Benchmarking Example");
    auto xbuf = XBuffer<GameData>::create(65536);  // 64KB buffer for 1000 items
    
#if HAS_CHRONO
    auto start = std::chrono::high_resolution_clock::now();
#endif
    
    // Insert 1000 items — reflection auto-injects allocator
    xbuf.edit([](GameData& game) {
        game.items.reserve(1000);
        for (int i = 0; i < 1000; i++) {
            game.items.emplace_back();
            auto& item = game.items.back();
            item.item_id = i;
            item.item_type = i % 3;
            item.quantity = i;
            std::string item_name = "Item_" + std::to_string(i);
            item.name = item_name.c_str();
        }
    }, 65536);
    if (!xbuf.ok()) throw XBadAlloc();
    
#if HAS_CHRONO
    auto end = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end - start);
    
    print_info("Operations", "1000 item insertions");
    print_info("Time", std::to_string(duration.count()) + " us");
    print_info("Avg per Item", std::to_string(duration.count() / 1000.0) + " us");
#else
    print_info("Operations", "1000 item insertions");
    print_info("Note", "Timing skipped (chrono unavailable on this compiler)");
#endif
}

// ============================================================================
// Demo 7: Advanced Features
// ============================================================================

void demo_advanced_features() {
    print_section("7. Advanced Features & Comparisons");
    
    print_subsection("Container Types");
    print_check("XVector<T> - Dynamic array (like std::vector)");
    print_check("XSet<T> - Unique elements (flat_set implementation)");
    print_check("XMap<K,V> - Key-value pairs (flat_map implementation)");
    print_check("XString - Offset-aware string container");
    
    print_subsection("next_cpp26 vs next_practical");
    std::cout << "\n";
    std::cout << "  +---------------------+-------------------+---------------------+\n";
    std::cout << "  | Feature             | next_practical    | next_cpp26          |\n";
    std::cout << "  +---------------------+-------------------+---------------------+\n";
    std::cout << "  | Reflection          | Boost.PFR         | C++26 std::meta     |\n";
    std::cout << "  | Code Generation     | Required (Python) | Not needed          |\n";
    std::cout << "  | ReflectionHint      | Required          | Not needed          |\n";
    std::cout << "  | Field Offset        | Manual calculation| std::meta::offset_of|\n";
    std::cout << "  | Member Iteration    | Template recursion| template for        |\n";
    std::cout << "  | External Deps       | Boost.PFR         | None (stdlib)       |\n";
    std::cout << "  | Compiler Support    | GCC/Clang/MSVC    | C++26 required      |\n";
    std::cout << "  +---------------------+-------------------+---------------------+\n";
    
    print_subsection("Memory Features");
    print_check("Dynamic buffer growth");
    print_check("Shrink-to-fit optimization");
    print_check("Compact wires and relayout in place");
    print_check("Zero-decode loading into a copied, validated VM payload");
    
    print_subsection("C++26 Reflection Features (Active)");
    print_check("std::meta::members_of - Get all struct members");
    print_check("std::meta::offset_of - Direct field offset");
    print_check("std::meta::type_of - Get member type");
    print_check("std::meta::name_of - Get member name (debugging)");
    print_check("template for - Compile-time iteration");
    print_check("Direct struct introspection (no aggregates needed)");
}

// ============================================================================
// Main Demo Entry Point
// ============================================================================

int main() {
    std::cout << R"(
+======================================================================+
|                                                                      |
|     XBuffer - Comprehensive Demo (C++26 Edition)      |
|                                                                      |
|     Offset-Based Data Structures with C++26 Reflection              |
|                                                                      |
+======================================================================+
)";

    std::cout << "  [OK] C++26 Reflection: ENABLED\n";
    std::cout << "\n";

    try {
        // Run all demos
        demo_basic_usage();
        demo_memory_management();
        demo_serialization();
        demo_type_signatures();
        demo_compaction();
        demo_performance();
        demo_advanced_features();
        
        // Summary
        print_section("Demo Complete");
        std::cout << "\n";
        std::cout << "  * All demonstrations completed successfully!\n";
        std::cout << "\n";
        std::cout << "  For more information:\n";
        std::cout << "     - Overview: README.md\n";
        std::cout << "     - Examples: examples/\n";
        std::cout << "     - Tests: tests/\n";
        std::cout << "\n";
        std::cout << "  Key Takeaways (next_cpp26):\n";
        std::cout << "     - C++26 reflection-based type signatures\n";
        std::cout << "     - No code generation required\n";
        std::cout << "     - Direct type introspection\n";
        std::cout << "     - Zero-decode serialization with explicit output copies\n";
        std::cout << "     - Memory-efficient growth strategy\n";
        std::cout << "\n";
        
        return 0;
        
    } catch (const std::exception& e) {
        std::cerr << "\n[ERROR] " << e.what() << "\n";
        return 1;
    }
}
