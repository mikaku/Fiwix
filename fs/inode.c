/*
 * fiwix/fs/inode.c
 *
 * Copyright 2018-2023, Jordi Sanfeliu. All rights reserved.
 * Distributed under the terms of the Fiwix License.
 */

/*
 * inode.c implements a cache with a free list as a doubly circular linked
 * list and a chained hash table with doubly linked lists.
 *
 * hash table
 * +--------+  +--------------+  +--------------+  +--------------+
 * | index  |  |prev|data|next|  |prev|data|next|  |prev|data|next|
 * |   0   --> | /  |    | --->  <--- |    | --->  <--- |    |  / |
 * +--------+  +--------------+  +--------------+  +--------------+
 * +--------+  +--------------+  +--------------+  +--------------+
 * | index  |  |prev|data|next|  |prev|data|next|  |prev|data|next|
 * |   1   --> | /  |    | --->  <--- |    | --->  <--- |    |  / |
 * +--------+  +--------------+  +--------------+  +--------------+
 *              (inode)           (inode)           (inode)
 *    ...
 */

#include <fiwix/asm.h>
#include <fiwix/kernel.h>
#include <fiwix/sleep.h>
#include <fiwix/sched.h>
#include <fiwix/fs.h>
#include <fiwix/filesystems.h>
#include <fiwix/stat.h>
#include <fiwix/errno.h>
#include <fiwix/mm.h>
#include <fiwix/stdio.h>
#include <fiwix/string.h>

#define INODE_HASH(dev, inode)	(((__dev_t)(dev) ^ (__ino_t)(inode)) % (NR_INO_HASH))
#define NR_INO_HASH	(inode_hash_table_size / sizeof(struct inode *))

#define NO_GROW		0
#define GROW_IF_NEEDED	1

struct inode *inode_table;		/* inode pool */
struct inode *inode_head;		/* head of free list */
struct inode **inode_hash_table;

static struct resource sync_resource = { 0, 0 };

static struct inode *add_inode_to_pool(void)
{
	unsigned int flags;
	struct inode *i;

	if(!(i = (struct inode *)kmalloc(sizeof(struct inode)))) {
		return NULL;
	}
	memset_b(i, 0, sizeof(struct inode));

	SAVE_FLAGS(flags); CLI();
	if(!inode_table) {
		inode_table = i;
	} else {
		i->prev = inode_table->prev;
		inode_table->prev->next = i;
	}
	inode_table->prev = i;
	RESTORE_FLAGS(flags);
	kstat.nr_inodes++;
	/* now this inode can be reclaimed */
	if(!kstat.inodes_reclaimed) {
		kstat.inodes_reclaimed = -1;
	}
	return i;
}

static void del_inode_from_pool(struct inode *i)
{
	unsigned int flags;
	struct inode *tmp;

	tmp = i;

	if(!i->next && !i->prev) {
		kfree((unsigned int)i);
		kstat.nr_inodes--;
		inode_table = NULL;
		return;
	}

	SAVE_FLAGS(flags); CLI();
	if(i->next) {
		i->next->prev = i->prev;
	}
	if(i->prev) {
		if(i != inode_table) {
			i->prev->next = i->next;
		}
	}
	if(!i->next) {
		inode_table->prev = i->prev;
	}
	if(i == inode_table) {
		inode_table = i->next;
	}
	RESTORE_FLAGS(flags);

	kfree((unsigned int)tmp);
	kstat.nr_inodes--;
}

static void insert_to_hash(struct inode *i)
{
	struct inode **h;
	int n;

	n = INODE_HASH(i->dev, i->inode);
	h = &inode_hash_table[n];

	if(!*h) {
		*h = i;
		(*h)->prev_hash = (*h)->next_hash = NULL;
	} else {
		i->prev_hash = NULL;
		i->next_hash = *h;
		(*h)->prev_hash = i;
		*h = i;
	}
}

static void remove_from_hash(struct inode *i)
{
	struct inode **h;
	int n;

	if(!i->inode) {
		return;
	}

	n = INODE_HASH(i->dev, i->inode);
	h = &inode_hash_table[n];

	while(*h) {
		if(*h == i) {
			if((*h)->next_hash) {
				(*h)->next_hash->prev_hash = (*h)->prev_hash;
			}
			if((*h)->prev_hash) {
				(*h)->prev_hash->next_hash = (*h)->next_hash;
			}
			if(h == &inode_hash_table[n]) {
				*h = (*h)->next_hash;
			}
			break;
		}
		h = &(*h)->next_hash;
	}
}

static void insert_on_free_list(struct inode *i)
{
	if(!inode_head) {
		inode_head = i;
	} else {
		i->prev_free = inode_head->prev_free;
		inode_head->prev_free->next_free = i;
	}
	inode_head->prev_free = i;
}

static void remove_from_free_list(struct inode *i)
{
	if(!inode_head) {
		return;
	}

	if(i->next_free) {
		i->next_free->prev_free = i->prev_free;
	}
	if(i->prev_free) {
		if(i != inode_head) {
			i->prev_free->next_free = i->next_free;
		}
	}
	if(!i->next_free) {
		inode_head->prev_free = i->prev_free;
	}
	if(i == inode_head) {
		inode_head = i->next_free;
	}
	i->prev_free = i->next_free = NULL;
}

static struct inode *get_free_inode(int mode)
{
	unsigned int flags;
	struct inode *i;

	if(mode == GROW_IF_NEEDED) {
		if(kstat.nr_inodes < kstat.max_inodes) {
			if(!(i = add_inode_to_pool())) {
				return NULL;
			}
			return i;
		}
	}

	SAVE_FLAGS(flags); CLI();
	if(!(i = inode_head)) {
		/* no more inodes on free list */
		RESTORE_FLAGS(flags);
		return NULL;
	}

	remove_from_free_list(i);
	remove_from_hash(i);
	i->i_mode = 0;
	i->i_uid = 0;
	i->i_size = 0;
	i->i_atime = 0;
	i->i_ctime = 0;
	i->i_mtime = 0;
	i->i_gid = 0;
	i->i_nlink = 0;
	i->i_blocks = 0;
	i->i_flags = 0;
	i->mount_point = NULL;
	i->state = 0;
	i->dev = 0;
	i->inode = 0;
	i->count = 0;
	i->rdev = 0;
	i->ops = NULL;
	i->sb = NULL;
	memset_b(&i->u, 0, sizeof(i->u));
	RESTORE_FLAGS(flags);
	return i;
}

static int read_inode(struct inode *i)
{
	int errno;

	inode_lock(i);
	errno = i->sb->ops->read_inode(i);
	inode_unlock(i);
	return errno;
}

static int write_inode(struct inode *i)
{
	int errno;

	if(i->sb && i->sb->ops && i->sb->ops->write_inode) {
		errno = i->sb->ops->write_inode(i);
	} else {
		/* PIPE_DEV inodes can't be flushed on disk */
		i->state &= ~INODE_DIRTY;
		errno = 0;
	}

	return errno;
}

static struct inode *search_inode_hash(__dev_t dev, __ino_t inode)
{
	struct inode *i;
	int n;

	n = INODE_HASH(dev, inode);
	i = inode_hash_table[n];

	while(i) {
		if(i->dev == dev && i->inode == inode) {
			return i;
		}
		i = i->next_hash;
	}

	return NULL;
}

static void wait_on_inode(struct inode *i)
{
	for(;;) {
		if(i->state & INODE_LOCKED) {
			sleep(i, PROC_UNINTERRUPTIBLE);
		} else {
			break;
		}
	}
}

void inode_lock(struct inode *i)
{
	unsigned int flags;

	for(;;) {
		SAVE_FLAGS(flags); CLI();
		if(i->state & INODE_LOCKED) {
			RESTORE_FLAGS(flags);
			sleep(i, PROC_UNINTERRUPTIBLE);
		} else {
			break;
		}
	}
	i->state |= INODE_LOCKED;
	RESTORE_FLAGS(flags);
}

void inode_unlock(struct inode *i)
{
	unsigned int flags;

	SAVE_FLAGS(flags); CLI();
	i->state &= ~INODE_LOCKED;
	wakeup(i);
	RESTORE_FLAGS(flags);
}

struct inode *ialloc(struct superblock *sb, int mode)
{
	struct inode *i;

	if((i = get_free_inode(GROW_IF_NEEDED))) {
		i->sb = sb;
		i->rdev = sb->dev;
		if(i->sb->ops->ialloc(i, mode)) {
			i->count = 1;
			i->sb = NULL;
			iput(i);
			return NULL;
		}
		i->dev = sb->dev;
		insert_to_hash(i);
		return i;
	}
	printk("WARNING: %s(): no more inodes on free list!\n", __FUNCTION__);
	return NULL;
}

struct inode *iget(struct superblock *sb, __ino_t inode)
{
	unsigned int flags;
	struct inode *i;

	if(!inode) {
		return NULL;
	}

	for(;;) {
		if((i = search_inode_hash(sb->dev, inode))) {
			SAVE_FLAGS(flags); CLI();
			if(i->state & INODE_LOCKED) {
				sleep(i, PROC_UNINTERRUPTIBLE);
				RESTORE_FLAGS(flags);
				continue;
			}
			if(i->mount_point) {
				i = i->mount_point;
			}
			inode_lock(i);
			if(!i->count) {
				remove_from_free_list(i);
			}
			i->count++;
			inode_unlock(i);
			RESTORE_FLAGS(flags);
			return i;
		}

		if(!(i = get_free_inode(GROW_IF_NEEDED))) {
			printk("WARNING: %s(): no more inodes on free list!\n", __FUNCTION__);
			return NULL;
		}

		SAVE_FLAGS(flags); CLI();
		i->dev = i->rdev = sb->dev;
		i->inode = inode;
		i->sb = sb;
		i->count = 1;
		RESTORE_FLAGS(flags);
		if(read_inode(i)) {
			SAVE_FLAGS(flags); CLI();
			i->count = 0;
			insert_on_free_list(i);
			RESTORE_FLAGS(flags);
			return NULL;
		}
		insert_to_hash(i);
		return i;
	}
}

int bmap(struct inode *i, __off_t offset, int mode)
{
	return i->ops->bmap(i, offset, mode);
}

int check_fs_busy(__dev_t dev, struct inode *root)
{
	struct inode *i;

	i = inode_table;
	while(i) {
		if(i->dev == dev && i->count) {
			if(i == root && i->count == 1) {
				i = i->next;
				continue;
			}
			/* FIXME: to be removed */
			printk("WARNING: root %d with count %d (on dev %d,%d)\n", root->inode, root->count, MAJOR(i->dev), MINOR(i->dev));
			printk("WARNING: inode %d with count %d (on dev %d,%d)\n", i->inode, i->count, MAJOR(i->dev), MINOR(i->dev));
			return 1;
		}
		i = i->next;
	}
	return 0;
}

void iput(struct inode *i)
{
	unsigned int flags;

	/* this solves the problem with rmdir('/') and iput(dir) which is NULL */
	if(!i) {
		return;
	}

	wait_on_inode(i);

	if(!i->count) {
		printk("WARNING: %s(): trying to free an already freed inode (%d)!\n", __FUNCTION__, i->inode);
		return;
	}

	if(--i->count > 0) {
		return;
	}

	inode_lock(i);
	if(!i->i_nlink) {
		if(i->sb && i->sb->ops && i->sb->ops->ifree) {
			i->sb->ops->ifree(i);
		}
		remove_from_hash(i);
	}
	if(i->state & INODE_DIRTY) {
		if(write_inode(i)) {
			printk("WARNING: %s(): can't write inode %d (%d,%d), will remain as dirty.\n", __FUNCTION__, i->inode, MAJOR(i->dev), MINOR(i->dev));
			if(!i->i_nlink) {
				remove_from_hash(i);
			}
			i->count++;
			inode_unlock(i);
			return;
		}
	}

	SAVE_FLAGS(flags); CLI();
	inode_unlock(i);

	if(i->rdev > FS_NODEV) {
		/* inodes from pseudo-filesystems don't need to be cached */
		remove_from_hash(i);
		del_inode_from_pool(i);
	} else {
		insert_on_free_list(i);
	}
	RESTORE_FLAGS(flags);
}

void sync_inodes(__dev_t dev)
{
	struct inode *i;

	i = inode_table;

	lock_resource(&sync_resource);
	while(i) {
		if(i->state & INODE_DIRTY) {
			if(!dev || i->dev == dev) {
				inode_lock(i);
				if(write_inode(i)) {
					printk("WARNING: %s(): can't write inode %d (%d,%d), will remain as dirty.\n", __FUNCTION__, i->inode, MAJOR(i->dev), MINOR(i->dev));
				}
				inode_unlock(i);
			}
		}
		i = i->next;
	}
	unlock_resource(&sync_resource);
}

void invalidate_inodes(__dev_t dev)
{
	unsigned int flags;
	struct inode *i;

	i = inode_table;
	SAVE_FLAGS(flags); CLI();

	while(i) {
		if(i->dev == dev) {
			inode_lock(i);
			remove_from_hash(i);
			inode_unlock(i);
		}
		i = i->next;
	}

	RESTORE_FLAGS(flags);
}

void reclaim_inodes(int buf_reclaimed)
{
	struct inode *i;
	int reclaimed;
	unsigned int flags;

	if(!kstat.inodes_reclaimed || buf_reclaimed == NR_BUF_RECLAIM) {
		return;
	}

	reclaimed = 0;
	for(;;) {
		if((i = get_free_inode(NO_GROW))) {
			SAVE_FLAGS(flags); CLI();
			del_inode_from_pool(i);
			RESTORE_FLAGS(flags);
			if(++reclaimed == NR_INODE_RECLAIM) {
				break;
			}
		} else {
			break;
		}
		if(buf_reclaimed > 0) {
			if(kstat.nr_inodes < NR_INODE_RECLAIM) {
				break;
			}
		}
	}
	if(!reclaimed) {
		printk("WARNING: %s(): no more inodes to reclaim!\n", __FUNCTION__);
	}
	kstat.inodes_reclaimed = reclaimed;
}

void inode_init(void)
{
	inode_table = inode_head = NULL;
	memset_b(inode_hash_table, 0, inode_hash_table_size);
	kstat.inodes_reclaimed = -1;
}
