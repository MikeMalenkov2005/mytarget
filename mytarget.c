#include <linux/device-mapper.h>

#include <linux/module.h>
#include <linux/init.h>
#include <linux/bio.h>

#include <linux/blkdev.h>
#include <linux/dax.h>
#include <linux/slab.h>

#define DM_MSG_PREFIX "mytarget"

struct my_sec
{
  struct hlist_node node;
  sector_t sector;
  unsigned int reads;
  unsigned int writes;
};

struct my_ctx
{
  atomic64_t violations;
  struct hlist_head list;
  struct dm_dev *dev;
  spinlock_t lock;
};

struct my_dat
{
  sector_t sector;
  unsigned int count;
  unsigned int dir;
};

static struct kmem_cache *my_sec_cache;

/* CONSTRUCTOR AND DESTRUCTOR FOR THE TARGET */

static int mytarget_ctr(struct dm_target *ti, unsigned int argc, char **argv)
{
  struct my_ctx *c;
  int ret;

  if (argc != 1) {
    ti->error = "Invalid argument count";
    return -EINVAL;
  }

  if (!(c = kzalloc(sizeof(*c), GFP_KERNEL)))
  {
    ti->error = "Cannot allocate a context";
    return -ENOMEM;
  }

  if ((ret = dm_get_device(ti, argv[0], dm_table_get_mode(ti->table), &c->dev)))
  {
    kfree(c);
    ti->error = "Device lookup failed";
    return ret;
  }

  ti->num_flush_bios = 1;
  ti->num_discard_bios = 1;
  ti->num_secure_erase_bios = 1;
  ti->num_write_zeroes_bios = 1;
  ti->flush_bypasses_map = true;
  ti->per_io_data_size = sizeof(struct my_dat);
  ti->private = c;
  return 0;
}

static void mytarget_dtr(struct dm_target *ti)
{
  struct my_ctx *c = ti->private;
  dm_put_device(ti, c->dev);
  kfree(c);
}

/* SECTOR TRACKING FUNCTIONS */

static struct my_sec *find_sector(struct my_ctx *c, sector_t sector)
{
  struct my_sec *s;
  hlist_for_each_entry(s, &c->list, node)
  {
    if (s->sector == sector) return s;
  }
  return NULL;
}

static struct my_sec *init_sector(struct my_ctx *c, sector_t sector)
{
  struct my_sec *s = kmem_cache_alloc(my_sec_cache, GFP_NOIO);
  if (s)
  {
    s->sector = sector;
    hlist_add_head(&s->node, &c->list);
  }
  return s;
}

static void free_sector(struct my_ctx *c, struct my_sec *s)
{
  hlist_del(&s->node);
  kmem_cache_free(my_sec_cache, s);
}

/* MAIN TARGET CALLBACKS */

static int mytarget_map(struct dm_target *ti, struct bio *bio)
{
  struct my_sec *s;
  unsigned int i, flags;
  struct my_ctx *c = ti->private;
  struct my_dat *d = dm_per_bio_data(bio, ti->per_io_data_size);

  bio_set_dev(bio, c->dev->bdev);
  d->sector = bio->bi_iter.bi_sector;
  d->count = bio_sectors(bio);
  d->dir = bio_data_dir(bio);

  i = d->count;
  spin_lock_irqsave(&c->lock, flags);

  while (i--)
  {
    s = find_sector(c, d->sector + i);
    if (!s && !(s = init_sector(c, d->sector + i)))
    {
      while (++i < d->count) free_sector(c, find_sector(c, d->sector + i));
      DMERR("Could not track the operation");
      return DM_MAPIO_KILL;
    }
    switch (d->dir)
    {
    case READ:
      s->reads++;
      if (s->writes)
      {
        atomic64_inc(&c->violations);
        DMINFO("Detected read violation on sector %llu", s->sector);
      }
      break;
    case WRITE:
      if (s->reads || s->writes++)
      {
        atomic64_inc(&c->violations);
        DMINFO("Detected write violation on sector %llu", s->sector);
      }
      break;
    }
  }

  spin_unlock_irqrestore(&c->lock, flags);

  return DM_MAPIO_REMAPPED;
}

static int mytarget_end_io(
    struct dm_target *ti, struct bio *bio, blk_status_t *error)
{
  struct my_sec *s;
  unsigned int i, flags;
  struct my_ctx *c = ti->private;
  struct my_dat *d = dm_per_bio_data(bio, ti->per_io_data_size);

  i = d->count;
  spin_lock_irqsave(&c->lock, flags);

  while (i--)
  {
    if ((s = find_sector(c, d->sector + i)))
    {
      switch (d->dir)
      {
      case READ:
        s->reads--;
        break;
      case WRITE:
        s->writes--;
        break;
      }
      if (!s->reads && !s->writes) free_sector(c, s);
    }
    else DMERR("Could not find the tracker for sector %llu", d->sector + i);
  }
  
  spin_unlock_irqrestore(&c->lock, flags);

  return DM_ENDIO_DONE;
}

static void mytarget_status(
    struct dm_target *ti, status_type_t type,
    unsigned int status_flags, char *result, unsigned int maxlen)
{
  struct my_ctx *c = ti->private;
  unsigned int sz = 0;

  switch (type)
  {
  case STATUSTYPE_INFO:
    DMEMIT("violations = %llu", atomic64_read(&c->violations));
    break;
  case STATUSTYPE_TABLE:
    DMEMIT("%s", c->dev->name);
    break;
  case STATUSTYPE_IMA:
    *result = '\0';
    break;
  }
}

/* MODULE INITIALIZATION */

static struct target_type mytarget =
{
  .name     = "mytarget",
  .version  = {1, 0, 0},
  .module   = THIS_MODULE,
  .ctr      = mytarget_ctr,
  .dtr      = mytarget_dtr,
  .map      = mytarget_map,
  .end_io   = mytarget_end_io,
  .status   = mytarget_status,
};

static int init_mytarget(void)
{
  int result;
  my_sec_cache =
    kmem_cache_create("my_sec_cache", sizeof(struct my_sec), 0, 0, NULL);
  if (!my_sec_cache)
  {
    DMERR("Failed to create a memory cache");
    return -ENOMEM;
  }
  if ((result = dm_register_target(&mytarget)) < 0)
  {
    kmem_cache_destroy(my_sec_cache);
    DMERR("Failed to register the target");
    return result;
  }
  return 0;
}

static void cleanup_mytarget(void)
{
  dm_unregister_target(&mytarget);
  kmem_cache_destroy(my_sec_cache);
}

module_init(init_mytarget);
module_exit(cleanup_mytarget);
MODULE_LICENSE("GPL");

