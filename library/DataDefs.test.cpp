#include "DataDefs.h"
#include "df/job_material_category.h"
#include <gtest/gtest.h>

TEST(DataDefs, bitfield_equality) {
    df::job_material_category a, b;
    a.bits.wood = b.bits.wood = true;
    EXPECT_TRUE(a == b);
    EXPECT_FALSE(a != b);

    b.bits.strand = true;
    EXPECT_FALSE(a == b);
    EXPECT_TRUE(a != b);
}
