#ifndef _LINUX_F2FS_NODE_CACHE_H
#define _LINUX_F2FS_NODE_CACHE_H

#include <linux/types.h>

struct page;
struct super_block;

struct f2fs_node_cache_ops {
	bool (*restore)(struct page *page);
	void (*invalidate)(struct super_block *sb, unsigned long nid);
};

int f2fs_register_node_cache(const struct f2fs_node_cache_ops *ops);
void f2fs_unregister_node_cache(const struct f2fs_node_cache_ops *ops);

#endif
