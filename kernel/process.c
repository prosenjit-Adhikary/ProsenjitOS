static int process_release_resources(struct pros_process *process) {
    if (!process) return -1;

    /*
     * Check the address-space destroy preconditions before close-all starts
     * consuming handles. Under the current single-CPU contract, neither
     * CR3 nor the process resource set can change between this check and
     * the immediately following teardown operations.
     */
    if (!address_space_can_destroy(&process->address_space)) return -1;
    if (handle_table_close_all(&process->handles) != 0) return -1;
    return address_space_destroy(&process->address_space);
}