/* Included inside FatFs f_write(), after computing the starting sector.
 * Extend only through a verified contiguous cluster chain on a WL drive.
 * A noncontiguous successor remains linked and is handled by the next loop.
 */
if (nor_erase_batch_on_drive(fs->pdrv) && fs->fs_type != FS_EXFAT) {
    const UINT max_sectors = (512U * 1024U) / SS(fs);
    DWORD run_cluster = fp->clust;
    UINT run_sectors = fs->csize - csect;
    if (cc > max_sectors) cc = max_sectors;
    if (run_sectors > cc) run_sectors = cc;
    while (run_sectors < cc) {
        const DWORD successor = create_chain(&fp->obj, run_cluster);
        if (successor == 1) ABORT(fs, FR_INT_ERR);
        if (successor == 0xFFFFFFFF) ABORT(fs, FR_DISK_ERR);
        if (successor == 0 || successor != run_cluster + 1) break;
        run_cluster = successor;
        const UINT remaining = cc - run_sectors;
        run_sectors += remaining < fs->csize ? remaining : fs->csize;
    }
    cc = run_sectors;
    fp->clust = run_cluster;
} else if (csect + cc > fs->csize) {
    cc = fs->csize - csect;
}
