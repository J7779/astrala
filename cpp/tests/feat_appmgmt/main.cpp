// Tests of astrala_feat_appmgmt (WP-23). Every write goes under .test-data/cpp-wp23/<build>/; nothing is downloaded
// (a fake release server on 127.0.0.1:18650-18699 serves fixture archives), launchctl is never run.
#include "test.hpp"
ASTRALA_TEST_MAIN
