############################################################################
#
# Anti-capture data sanitization module.
#
############################################################################

px4_add_module(
	MODULE modules__data_sanitizer
	MAIN data_sanitizer
	SRCS
		DataSanitizer.cpp
		DataSanitizer.hpp
	MODULE_CONFIG
		module.yaml
	)
