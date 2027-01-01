/* Rust imgadm builds a new filesystem in zones/<uuid>-partial/image.
 * Keep the nested dataset exception specific to that staging layout.
 * The caller must check the actual holder and its properties separately. */
#pragma once

static inline int
image_holder(const char *dataset)
{
	if (__builtin_strncmp(dataset, "zones/", 6))
		return 0;
	const char *uuid = dataset + 6;
	for (unsigned i = 0; i < 36; i++) {
		char c = uuid[i];
		if (i == 8 || i == 13 || i == 18 || i == 23) {
			if (c != '-')
				return 0;
		} else if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f')) {
			return 0;
		}
	}
	return !__builtin_strcmp(uuid + 36, "-partial");
}

static inline int
staged_image(const char *dataset)
{
	char holder[sizeof ("zones/00000000-0000-0000-0000-000000000000-partial")];
	if (__builtin_strlen(dataset) != sizeof (holder) - 1 + sizeof ("/image") - 1 ||
	    __builtin_strcmp(dataset + sizeof (holder) - 1, "/image"))
		return 0;
	__builtin_memcpy(holder, dataset, sizeof (holder) - 1);
	holder[sizeof (holder) - 1] = 0;
	return image_holder(holder);
}
