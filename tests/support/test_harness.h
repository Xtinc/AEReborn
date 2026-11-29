#ifndef AEREBORN_TESTS_TEST_HARNESS_H
#define AEREBORN_TESTS_TEST_HARNESS_H

#include "test_common.h"
#include "core/error_handling.h"
#include <utility>

namespace aereborn
{
namespace test
{

template <class Exception, class Operation> void expect_exception(Operation operation)
{
    try
    {
        operation();
    }
    catch (const Exception &)
    {
        return;
    }
    check(false, "Expected exception was not thrown");
}

} // namespace test
} // namespace aereborn

#endif // AEREBORN_TESTS_TEST_HARNESS_H
