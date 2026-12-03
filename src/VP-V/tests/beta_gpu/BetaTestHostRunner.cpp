// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Bridges Bill's untouched BetaParametersTests.cpp (`int main()`) into
// VideoProcessorBetaTestsHost.dll's `RunBetaTestMain()` alongside VP-V's
// BetaGpuTests pre/post checks (zero edits to Bill's BetaParametersTests.cpp).

#define main RunBillBetaParametersMain
#include "../../../VideoProcessor-BetaTests/BetaParametersTests.cpp"
#undef main

namespace Vpv::BetaTests
{
	int RunPreParameterChecks();
	int RunPostParameterChecks();
}

int RunBetaTestMain()
{
	const int pre = Vpv::BetaTests::RunPreParameterChecks();
	if (pre >= 0)
		return pre;
	const int rc = RunBillBetaParametersMain();
	if (rc != 0)
		return rc;
	return Vpv::BetaTests::RunPostParameterChecks();
}
