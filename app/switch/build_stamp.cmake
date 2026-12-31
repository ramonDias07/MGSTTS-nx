# Fase198: the time of this build, for the auto updater (mgs_update.cpp): a build made after a release is never
# replaced by it. Run at every build by the mgs_build_stamp target.
string(TIMESTAMP now "%s" UTC)
file(WRITE "${OUT}" "#define MGS_BUILD_UNIX ${now}\n")
