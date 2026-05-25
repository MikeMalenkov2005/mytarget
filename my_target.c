#include <linux/device-mapper.h>

#include <linux/module.h>
#include <linux/init.h>
#include <linux/bio.h>

#include <linux/blkdev.h>
#include <linux/dax.h>
#include <linux/slab.h>

#define DM_MSG_PREFIX "my_target"

struct my_sec
{
  atomic_t reads;
  atomic_t writes;
};

struct my_ctx
{
  atomic64_t races;
  struct dm_dev *dev;
  struct my_sec slots[];
};

struct my_dat
{
  sector_t sector;
  unsigned int count;
  unsigned int dir;
};

static int my_target_ctr(struct dm_target *ti, unsigned int argc, char **argv)
{
  struct my_ctx *c;
  sector_t size;
  int ret;

  if (argc != 1) {
    ti->error = "Invalid argument count";
    return -EINVAL;
  }

  size = dm_table_get_size(ti->table);
  if (!(c = kzalloc(sizeof(*c) + size * sizeof(*c->slots), GFP_KERNEL)))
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

static void my_target_dtr(struct dm_target *ti)
{
  struct my_ctx *c = ti->private;
  dm_put_device(ti, c->dev);
  kfree(c);
}

static int my_target_map(struct dm_target *ti, struct bio *bio)
{
  struct my_ctx *c = ti->private;
  struct my_dat *d = dm_per_bio_data(bio, ti->per_io_data_size);
  struct my_sec *s;
  unsigned int i;
  
  bio_set_dev(bio, c->dev->bdev);
  d->sector = bio->bi_iter.bi_sector;
  d->count = bio_sectors(bio);
  d->dir = bio_data_dir(bio);

  s = c->slots + d->sector;
  i = d->count;

  if (i) switch (d->dir)
  {
  case READ:
    while (i--)
    {
      if (atomic_read(&s[i].writes))
      {
        atomic64_inc(&c->races);
        DMERR("Read violation for sector %llu", bio->bi_iter.bi_sector + i);
      }
      atomic_inc(&s[i].reads);
    }
    break;
  case WRITE:
    while (i--)
    {
      if (atomic_fetch_inc(&s[i].writes) || atomic_read(&s[i].reads))
      {
        atomic64_inc(&c->races);
        DMERR("Write violation for sector %llu", bio->bi_iter.bi_sector + i);
      }
    }
    break;
  }

  return DM_MAPIO_REMAPPED;
}

static int my_target_end_io(
    struct dm_target *ti, struct bio *bio, blk_status_t *error)
{
  struct my_ctx *c = ti->private;
  struct my_dat *d = dm_per_bio_data(bio, ti->per_io_data_size);
  struct my_sec *s;
  unsigned int i;

  s = c->slots + d->sector;
  i = d->count;

  if (i) switch (d->dir)
  {
  case READ:
    while (i--) atomic_dec(&s[i].reads);
    break;
  case WRITE:
    while (i--) atomic_dec(&s[i].writes);
    break;
  }

  return DM_ENDIO_DONE;
}

static void my_target_status(
    struct dm_target *ti, status_type_t type,
    unsigned int status_flags, char *result, unsigned int maxlen)
{
  struct my_ctx *c = ti->private;
  unsigned int sz = 0;

  switch (type)
  {
  case STATUSTYPE_INFO:
    DMEMIT("violations = %llu", atomic64_read(&c->races));
    break;
  case STATUSTYPE_TABLE:
    DMEMIT("%s", c->dev->name);
    break;
  case STATUSTYPE_IMA:
    *result = '\0';
    break;
  }
}

static struct target_type my_target =
{
  .name     = "my_target",
  .version  = {1, 0, 0},
  .module   = THIS_MODULE,
  .ctr      = my_target_ctr,
  .dtr      = my_target_dtr,
  .map      = my_target_map,
  .end_io   = my_target_end_io,
  .status   = my_target_status,
};

static int init_my_target(void)
{
  int result;
  result = dm_register_target(&my_target);
  if(result < 0)
    printk(KERN_CRIT "\n Error in registering target \n");
  return 0;
}

static void cleanup_my_target(void)
{
  dm_unregister_target(&my_target);
}

module_init(init_my_target);
module_exit(cleanup_my_target);
MODULE_LICENSE("GPL");

