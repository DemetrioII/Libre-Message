load("@rules_cc//cc:defs.bzl", "cc_library", "cc_test")

cc_library(
    name = "tls_test_identity",
    testonly = True,
    hdrs = ["tls_test_identity.hpp"],
    copts = ["-std=c++23"],
    linkopts = ["-lcrypto"],
    visibility = ["//net:__subpackages__"],
)

cc_test(
    name = "e2e_test",
    srcs = ["e2e_test.cpp"],
    copts = [
        "-std=c++23",
    ],
    data = [
        "//:application",
    ],
    linkopts = [
        "-pthread",
        "-lssl",
        "-lcrypto",
    ],
    tags = ["e2e"],
    timeout = "short",
    deps = [
        "//models:models",
        "@googletest//:gtest_main",
    ],
)
