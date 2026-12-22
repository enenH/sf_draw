    .text
    .p2align 4

    .global sf_queue_buffer_entry
    .type sf_queue_buffer_entry, %function
sf_queue_buffer_entry:
    .inst 0xd50324df // bti jc
    b sf_queue_buffer_impl
    .size sf_queue_buffer_entry, .-sf_queue_buffer_entry

    .global sf_queue_buffer_deprecated_entry
    .type sf_queue_buffer_deprecated_entry, %function
sf_queue_buffer_deprecated_entry:
    .inst 0xd50324df // bti jc
    b sf_queue_buffer_deprecated_impl
    .size sf_queue_buffer_deprecated_entry, .-sf_queue_buffer_deprecated_entry
