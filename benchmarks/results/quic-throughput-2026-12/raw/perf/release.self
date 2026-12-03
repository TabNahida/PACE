# To display the perf.data header info, please use --header/--header-only options.
#
#
# Total Lost Samples: 0
#
# Samples: 710  of event 'cycles:P'
# Event count (approx.): 958812190
#
# Overhead  Command          Shared Object         Symbol                                                                                                                                                                                                 
# ........  ...............  ....................  .......................................................................................................................................................................................................
#
     6.80%  pace_quic_trans  [kernel.kallsyms]     [k] entry_SYSRETQ_unsafe_stack
     6.02%  pace_quic_trans  pace_quic_transport   [.] _aesni_ctr32_ghash_6x
     2.88%  pace_quic_trans  pace_quic_transport   [.] read_checked(read_checked(pace::quic::stream&, unsigned long, char)::_Z12read_checkedRN4pace4quic6streamEmc.Frame*) [clone .actor]
     1.44%  pace_quic_trans  [kernel.kallsyms]     [k] memset_orig
     1.29%  pace_quic_trans  [kernel.kallsyms]     [k] syscall_return_via_sysret
     1.29%  pace_quic_trans  [kernel.kallsyms]     [k] __netif_receive_skb_core.constprop.0
     1.19%  pace_quic_trans  [kernel.kallsyms]     [k] __raw_callee_save___pv_queued_spin_unlock
     1.15%  pace_quic_trans  [kernel.kallsyms]     [k] net_rx_action
     1.15%  pace_quic_trans  pace_quic_transport   [.] aesni_encrypt
     1.15%  pace_quic_trans  pace_quic_transport   [.] conn_write_pkt
     1.14%  pace_quic_trans  pace_quic_transport   [.] conn_recv_pkt
     1.14%  pace_quic_trans  [kernel.kallsyms]     [k] entry_SYSCALL_64
     1.01%  pace_quic_trans  [kernel.kallsyms]     [k] _raw_spin_lock_irqsave
     1.01%  pace_quic_trans  [kernel.kallsyms]     [k] __check_object_size
     1.00%  pace_quic_trans  [kernel.kallsyms]     [k] __rcu_read_unlock
     0.98%  pace_quic_trans  [kernel.kallsyms]     [k] fib_table_lookup
     0.86%  pace_quic_trans  libc.so.6             [.] 0x000000000016c053
     0.85%  pace_quic_trans  pace_quic_transport   [.] CRYPTO_gcm128_decrypt_ctr32
     0.83%  pace_quic_trans  [kernel.kallsyms]     [k] fdget
     0.83%  pace_quic_trans  pace_quic_transport   [.] ossl_param_find_pidx
     0.83%  pace_quic_trans  [kernel.kallsyms]     [k] __udp_enqueue_schedule_skb
     0.72%  pace_quic_trans  [kernel.kallsyms]     [k] _raw_spin_lock_irq
     0.72%  pace_quic_trans  [kernel.kallsyms]     [k] ip_finish_output2
     0.72%  pace_quic_trans  [kernel.kallsyms]     [k] udp_sendmsg
     0.72%  pace_quic_trans  pace_quic_transport   [.] gcm_cipher_internal
     0.71%  pace_quic_trans  [kernel.kallsyms]     [k] rep_movs_alternative
     0.70%  pace_quic_trans  pace_quic_transport   [.] gcm_init
     0.67%  pace_quic_trans  libc.so.6             [.] malloc
     0.58%  pace_quic_trans  [kernel.kallsyms]     [k] __ip_make_skb
     0.58%  pace_quic_trans  libc.so.6             [.] 0x000000000016b682
     0.58%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_gaptr_push
     0.58%  pace_quic_trans  pace_quic_transport   [.] EVP_CIPHER_get_nid
     0.58%  pace_quic_trans  [kernel.kallsyms]     [k] dev_hard_start_xmit
     0.58%  pace_quic_trans  pace_quic_transport   [.] aesni_ecb_encrypt
     0.58%  pace_quic_trans  [kernel.kallsyms]     [k] udp_send_skb
     0.58%  pace_quic_trans  libc.so.6             [.] clock_gettime
     0.58%  pace_quic_trans  [kernel.kallsyms]     [k] __virt_addr_valid
     0.58%  pace_quic_trans  pace_quic_transport   [.] gcm_ghash_avx
     0.57%  pace_quic_trans  libc.so.6             [.] 0x000000000016b807
     0.57%  pace_quic_trans  pace_quic_transport   [.] ossl_param_construct
     0.57%  pace_quic_trans  [kernel.kallsyms]     [k] __usecs_to_jiffies
     0.57%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_addr_eq
     0.57%  pace_quic_trans  libc.so.6             [.] 0x000000000016b6be
     0.56%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_ksl_insert
     0.56%  pace_quic_trans  [kernel.kallsyms]     [k] kmalloc_size_roundup
     0.55%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_crypto_decrypt
     0.47%  pace_quic_trans  pace_quic_transport   [.] ossl_fnv1a_hash
     0.44%  pace_quic_trans  pace_quic_transport   [.] pace::quic::detail::connection_state::transmit()
     0.43%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_conn_writev_stream_versioned
     0.43%  pace_quic_trans  [kernel.kallsyms]     [k] fib_lookup_good_nhc
     0.43%  pace_quic_trans  pace_quic_transport   [.] pace::quic::detail::connection_state::flush() [clone .part.0]
     0.43%  pace_quic_trans  [kernel.kallsyms]     [k] _raw_spin_lock
     0.43%  pace_quic_trans  pace_quic_transport   [.] EVP_EncryptFinal_ex
     0.43%  pace_quic_trans  [kernel.kallsyms]     [k] _raw_spin_lock_bh
     0.43%  pace_quic_trans  pace_quic_transport   [.] pace::quic::detail::connection_state::get_stream(long, bool)
     0.43%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_path_eq
     0.43%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_map_find
     0.43%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_ksl_update_key
     0.43%  pace_quic_trans  [kernel.kallsyms]     [k] ep_poll_callback
     0.43%  pace_quic_trans  pace_quic_transport   [.] EVP_DecryptUpdate
     0.43%  pace_quic_trans  [kernel.kallsyms]     [k] aa_inet_msg_perm
     0.43%  pace_quic_trans  [kernel.kallsyms]     [k] __udp4_lib_lookup
     0.43%  pace_quic_trans  libc.so.6             [.] cfree
     0.43%  pace_quic_trans  pace_quic_transport   [.] CRYPTO_gcm128_encrypt_ctr32
     0.43%  pace_quic_trans  pace_quic_transport   [.] CRYPTO_gcm128_aad
     0.43%  pace_quic_trans  [kernel.kallsyms]     [k] siphash_3u32
     0.42%  pace_quic_trans  [kernel.kallsyms]     [k] current_check_access_socket
     0.42%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_conn_internal_expiry
     0.42%  pace_quic_trans  [kernel.kallsyms]     [k] udp4_lib_lookup2
     0.42%  pace_quic_trans  [kernel.kallsyms]     [k] ip_route_output_key_hash_rcu
     0.42%  pace_quic_trans  [kernel.kallsyms]     [k] do_syscall_64
     0.42%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_cpymem
     0.42%  pace_quic_trans  [kernel.kallsyms]     [k] enqueue_to_backlog
     0.42%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_rtb_lost_pkt_ts
     0.41%  pace_quic_trans  [kernel.kallsyms]     [k] process_backlog
     0.29%  pace_quic_trans  pace_quic_transport   [.] ossl_cipher_generic_block_update
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] entry_SYSCALL_64_safe_stack
     0.29%  pace_quic_trans  libc.so.6             [.] 0x000000000016b6b9
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] _find_next_bit
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] __alloc_skb
     0.29%  pace_quic_trans  pace_quic_transport   [.] conn_prepare_key_update
     0.29%  pace_quic_trans  pace_quic_transport   [.] pace::quic::detail::engine::receive()
     0.29%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_acktr_add
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] ip_rcv
     0.29%  pace_quic_trans  pace_quic_transport   [.] EVP_CIPHER_CTX_get_block_size
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] sock_wfree
     0.29%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_crypto_encrypt
     0.29%  pace_quic_trans  pace_quic_transport   [.] EVP_EncryptUpdate
     0.29%  pace_quic_trans  libc.so.6             [.] 0x000000000008f3a7
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] x64_sys_call
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] __kmalloc_node_track_caller_noprof
     0.29%  pace_quic_trans  pace_quic_transport   [.] conn_recv_stream
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] backlog_lock_irq_save
     0.29%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_ppe_final
     0.29%  pace_quic_trans  libc.so.6             [.] sendto
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] udp_recvmsg
     0.29%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_ksl_end
     0.29%  pace_quic_trans  pace_quic_transport   [.] pace::io_context::run()
     0.29%  pace_quic_trans  pace_quic_transport   [.] evp_cipher_init_internal
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] __sys_recvfrom
     0.29%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_rtb_recv_ack
     0.29%  pace_quic_trans  [vdso]                [.] __vdso_clock_gettime
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] __dev_queue_xmit
     0.29%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_ksl_range_exclusive_search
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] __ip_select_ident
     0.29%  pace_quic_trans  pace_quic_transport   [.] EVP_CIPHER_CTX_get_params
     0.29%  pace_quic_trans  pace_quic_transport   [.] gcm_gmult_clmul
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] percpu_counter_add_batch
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] kfree
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] __rcu_read_lock
     0.29%  pace_quic_trans  pace_quic_transport   [.] conn_verify_ecn
     0.29%  pace_quic_trans  [kernel.kallsyms]     [k] apparmor_socket_sock_rcv_skb
     0.29%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_pq_empty
     0.29%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_pkt_decode_hd_short
     0.28%  pace_quic_trans  libc.so.6             [.] 0x000000000016b586
     0.28%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_conn_read_pkt_versioned
     0.28%  pace_quic_trans  libc.so.6             [.] epoll_ctl
     0.28%  pace_quic_trans  pace_quic_transport   [.] _aesni_ctr32_6x
     0.28%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_conn_write_vmsg
     0.28%  pace_quic_trans  pace_quic_transport   [.] ngtcp2_put_uvarintlen
     0.28%  pace_quic_trans  pace_quic_transport   [.] EVP_CIPHER_CTX_get_iv_length
     0.28%  pace_quic_trans  pace_quic_transport   [.] CRYPTO_gcm128_setiv
     0.28%  pace_quic_trans  [kernel.kallsyms]     [k] udp_unicast_rcv_skb
     0.27%  pace_quic_trans  [kernel.kallsyms]     [k] _find_first_bit
     0.27%  pace_quic_trans  [kernel.kallsyms]     [k] try_charge_memcg
     0.27%  pace_quic_trans  [kernel.kallsyms]     [k] kmalloc_reserve
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] ip_local_deliver
     0.25%  pace_quic_trans  pace_quic_transport   [.] WPACKET_reserve_bytes
     0.22%  pace_quic_trans  pace_quic_transport   [.] ossl_tolower


#
# (Tip: To set sample time separation other than 100ms with --sort time use --time-quantum)
#
