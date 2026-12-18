#include <iostream>
#include <cstdint>
#include "../Common/HashMap.h"

#define CHECK(condition)                              \
    do {                                              \
        if (!(condition)) {                           \
            std::cout << "FAILED at line "            \
                      << __LINE__ << ": "             \
                      << #condition << "\n";          \
            return 1;                                 \
        }                                             \
    } while (0)

int main()
{
    HashMap map{};

    CHECK(HashMapInit(&map));
    CHECK(map.count == 0);
    CHECK(map.bucketCount == 16);

    SOCKET found = INVALID_SOCKET;

    // Dodavanje i pronalazenje
    CHECK(HashMapInsert(&map, 5, static_cast<SOCKET>(100)));
    CHECK(HashMapInsert(&map, 8, static_cast<SOCKET>(200)));

    CHECK(HashMapFind(&map, 5, &found));
    CHECK(found == static_cast<SOCKET>(100));

    CHECK(HashMapFind(&map, 8, &found));
    CHECK(found == static_cast<SOCKET>(200));

    // Duplirani ID se odbija
    CHECK(!HashMapInsert(&map, 5, static_cast<SOCKET>(300)));
    CHECK(map.count == 2);

    // Nepostojeci ID
    CHECK(!HashMapFind(&map, 999, &found));

    // Brisanje
    CHECK(HashMapRemove(&map, 5));
    CHECK(!HashMapFind(&map, 5, &found));
    CHECK(!HashMapRemove(&map, 5));

    HashMapDestroy(&map);

    // Kolizije u pocetnoj tabeli
    CHECK(HashMapInit(&map));

    CHECK(HashMapInsert(&map, 1, static_cast<SOCKET>(11)));
    CHECK(HashMapInsert(&map, 17, static_cast<SOCKET>(17)));
    CHECK(HashMapInsert(&map, 33, static_cast<SOCKET>(33)));

    CHECK(HashMapRemove(&map, 17));

    CHECK(HashMapFind(&map, 1, &found));
    CHECK(found == static_cast<SOCKET>(11));
    CHECK(HashMapFind(&map, 33, &found));
    CHECK(found == static_cast<SOCKET>(33));

    HashMapDestroy(&map);

    // Test sa 10.000 registracija
    CHECK(HashMapInit(&map));

    for (int32_t i = 0; i < 10000; i++)
    {
        CHECK(HashMapInsert(
            &map, i, static_cast<SOCKET>(i + 1)
        ));
    }

    CHECK(map.count == 10000);
    CHECK(map.bucketCount > HASHMAP_INITIAL_CAPACITY);

    for (int32_t i = 0; i < 10000; i++)
    {
        CHECK(HashMapFind(&map, i, &found));
        CHECK(found == static_cast<SOCKET>(i + 1));
    }

    for (int32_t i = 0; i < 10000; i++)
    {
        CHECK(HashMapRemove(&map, i));
    }

    CHECK(map.count == 0);

    // Negativni kljucevi
    CHECK(HashMapInsert(&map, -5, static_cast<SOCKET>(50)));
    CHECK(HashMapFind(&map, -5, &found));
    CHECK(found == static_cast<SOCKET>(50));

    HashMapDestroy(&map);

    CHECK(map.buckets == nullptr);
    CHECK(map.count == 0);

    std::cout << "ALL HASH MAP TESTS PASSED\n";
    return 0;
}
