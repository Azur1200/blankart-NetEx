CPMAddPackage(
	NAME opus
	VERSION 1.5.2
	URL "https://github.com/xiph/opus/archive/refs/tags/v1.5.2.zip"
	EXCLUDE_FROM_ALL ON
)

if(opus_ADDED)
	add_library(Opus::opus ALIAS opus)
endif()

CPMAddPackage(
	NAME libsndfile-fork
	VERSION 1.2.3
	URL "https://codeberg.org/NepDisk/libsndfile-fork/archive/1.2.3.zip"
	EXCLUDE_FROM_ALL ON
)
