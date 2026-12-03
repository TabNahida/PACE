# To display the perf.data header info, please use --header/--header-only options.
#
#
# Total Lost Samples: 0
#
# Samples: 1K of event 'cycles:P'
# Event count (approx.): 1623740868
#
# Overhead  Command          Shared Object         Symbol                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         
# ........  ...............  ....................  .......................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................
#
     6.48%  pace_quic_trans  [kernel.kallsyms]     [k] entry_SYSRETQ_unsafe_stack
     3.32%  pace_quic_trans  pace_quic_transport   [.] _aesni_ctr32_ghash_6x
     2.71%  pace_quic_trans  [kernel.kallsyms]     [k] entry_SYSCALL_64
     1.70%  pace_quic_trans  pace_quic_transport   [.] read_checked(read_checked(pace::quic::native::stream&, unsigned long, char)::_Z12read_checkedRN4pace4quic6native6streamEmc.Frame*) [clone .actor]
     1.56%  pace_quic_trans  [kernel.kallsyms]     [k] syscall_return_via_sysret
     1.45%  pace_quic_trans  pace_quic_transport   [.] bool pace::quic::native::connection_state::send_packet<false>(pace::quic::wire::kind, std::span<unsigned char const, 18446744073709551615ul>, std::shared_ptr<pace::quic::native::transmission>, pace::quic::native::path_view const*, std::span<unsigned char const, 18446744073709551615ul>, pace::quic::native::packet_probe)
     1.40%  pace_quic_trans  libc.so.6             [.] malloc
     1.19%  pace_quic_trans  pace_quic_transport   [.] inc_128
     1.18%  pace_quic_trans  libc.so.6             [.] cfree
     1.01%  pace_quic_trans  [kernel.kallsyms]     [k] fdget
     0.94%  pace_quic_trans  pace_quic_transport   [.] void pace::quic::native::connection_state::flush<false>()
     0.93%  pace_quic_trans  pace_quic_transport   [.] pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::port::send(pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::port::send(std::span<std::byte const, 18446744073709551615ul>, pace::udp::endpoint, bool, pace::udp::packet_info const*)::_ZZN4pace4quic13engine_access7factoryINS0_16default_policiesEZNS1_7factoryIS3_EENS0_6native14policy_factoryEvEUlvE_ZNS1_7factoryIS3_S7_EES6_T0_NSt11conditionalIX9is_same_vINT_9packet_ioENS0_2io8injectedEEESt8optionalISE_EDnE4typeEEUlvE_EES6_S9_SI_T1_EN4port4sendESt4spanIKSt4byteLm18446744073709551615EENS_3udp8endpointEbPKNSQ_11packet_infoE.Frame*) [clone .actor]
     0.85%  pace_quic_trans  pace_quic_transport   [.] pace::io_context::run_loop()
     0.85%  pace_quic_trans  pace_quic_transport   [.] aesni_encrypt
     0.83%  pace_quic_trans  [kernel.kallsyms]     [k] rep_movs_alternative
     0.77%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::connection_state::bundle(pace::quic::native::packet_space const&, unsigned long) const
     0.68%  pace_quic_trans  pace_quic_transport   [.] evp_cipher_init_internal
     0.68%  pace_quic_trans  [kernel.kallsyms]     [k] aa_inet_msg_perm
     0.68%  pace_quic_trans  pace_quic_transport   [.] gcm_cipher_internal
     0.68%  pace_quic_trans  pace_quic_transport   [.] pace::udp::socket::send_impl(pace::udp::socket::send_impl<false>(std::span<std::byte const, 18446744073709551615ul>, pace::udp::endpoint, pace::udp::packet_info const*)::_ZN4pace3udp6socket9send_implILb0EEENS_4taskINSt11conditionalIXT_ENS_6resultImEEmE4typeEEESt4spanIKSt4byteLm18446744073709551615EENS0_8endpointEPKNS0_11packet_infoE.Frame*) [clone .actor]
     0.67%  pace_quic_trans  [kernel.kallsyms]     [k] ip_route_output_key_hash_rcu
     0.60%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::engine::send(pace::udp::endpoint, std::vector<unsigned char, std::allocator<unsigned char> >, pace::quic::native::socket_binding const*, bool, bool, std::weak_ptr<pace::quic::native::connection_state>, unsigned int, pace::udp::packet_info const*, bool)
     0.60%  pace_quic_trans  pace_quic_transport   [.] aesni_gcm_encrypt
     0.60%  pace_quic_trans  pace_quic_transport   [.] pace::udp::socket::receive_impl(pace::udp::socket::receive_impl<false>(std::span<std::byte, 18446744073709551615ul>, pace::udp::packet_info*)::_ZN4pace3udp6socket12receive_implILb0EEENS_4taskINSt11conditionalIXT_ENS_6resultINS0_8datagramEEES6_E4typeEEESt4spanISt4byteLm18446744073709551615EEPNS0_11packet_infoE.Frame*) [clone .actor]
     0.60%  pace_quic_trans  [kernel.kallsyms]     [k] __check_object_size
     0.59%  pace_quic_trans  pace_quic_transport   [.] ossl_param_construct
     0.59%  pace_quic_trans  pace_quic_transport   [.] aesni_ctr32_encrypt_blocks
     0.52%  pace_quic_trans  [vdso]                [.] 0x000000000000092e
     0.51%  pace_quic_trans  [kernel.kallsyms]     [k] __virt_addr_valid
     0.51%  pace_quic_trans  pace_quic_transport   [.] cipher_generic_init_internal
     0.51%  pace_quic_trans  [kernel.kallsyms]     [k] ip_finish_output2
     0.51%  pace_quic_trans  pace_quic_transport   [.] aesni_ecb_encrypt
     0.50%  pace_quic_trans  pace_quic_transport   [.] ossl_prov_drbg_generate
     0.50%  pace_quic_trans  [kernel.kallsyms]     [k] __alloc_skb
     0.50%  pace_quic_trans  pace_quic_transport   [.] void pace::quic::native::connection_state::frames<false>(pace::quic::wire::kind, pace::quic::wire::plaintext const&, unsigned long, pace::quic::native::path_view)
     0.50%  pace_quic_trans  pace_quic_transport   [.] EVP_CIPHER_CTX_ctrl
     0.43%  pace_quic_trans  [kernel.kallsyms]     [k] __udp_enqueue_schedule_skb
     0.43%  pace_quic_trans  [kernel.kallsyms]     [k] _raw_spin_lock
     0.43%  pace_quic_trans  [kernel.kallsyms]     [k] __raw_callee_save___pv_queued_spin_unlock
     0.43%  pace_quic_trans  pace_quic_transport   [.] CRYPTO_gcm128_encrypt_ctr32
     0.43%  pace_quic_trans  [kernel.kallsyms]     [k] raw_local_deliver
     0.43%  pace_quic_trans  [kernel.kallsyms]     [k] fib_compute_spec_dst
     0.42%  pace_quic_trans  pace_quic_transport   [.] EVP_EncryptUpdate
     0.42%  pace_quic_trans  pace_quic_transport   [.] void pace::quic::native::connection_state::ack<false>(pace::quic::wire::kind, pace::quic::wire::frame const&, bool, unsigned int)
     0.42%  pace_quic_trans  libc.so.6             [.] 0x00000000000589e0
     0.42%  pace_quic_trans  pace_quic_transport   [.] gcm_ghash_avx
     0.42%  pace_quic_trans  pace_quic_transport   [.] ossl_cipher_generic_block_update
     0.42%  pace_quic_trans  [kernel.kallsyms]     [k] loopback_xmit
     0.41%  pace_quic_trans  [kernel.kallsyms]     [k] __ip_append_data
     0.38%  pace_quic_trans  pace_quic_transport   [.] EVP_DecodeUpdate
     0.36%  pace_quic_trans  pace_quic_transport   [.] ossl_fnv1a_hash
     0.34%  pace_quic_trans  pace_quic_transport   [.] _aesni_encrypt3
     0.34%  pace_quic_trans  pace_quic_transport   [.] std::__shared_ptr<pace::quic::native::engine, (__gnu_cxx::_Lock_policy)2>::__shared_ptr(std::__weak_ptr<pace::quic::native::engine, (__gnu_cxx::_Lock_policy)2> const&, std::nothrow_t)
     0.34%  pace_quic_trans  [kernel.kallsyms]     [k] _raw_spin_lock_irqsave
     0.34%  pace_quic_trans  [kernel.kallsyms]     [k] __udp4_lib_lookup
     0.34%  pace_quic_trans  [kernel.kallsyms]     [k] __local_bh_enable_ip
     0.34%  pace_quic_trans  [kernel.kallsyms]     [k] __srcu_read_lock
     0.34%  pace_quic_trans  [kernel.kallsyms]     [k] entry_SYSCALL_64_safe_stack
     0.34%  pace_quic_trans  pace_quic_transport   [.] pace::promise_base::operator new(unsigned long)
     0.34%  pace_quic_trans  pace_quic_transport   [.] pace::io_context::timer_handle::cancel()
     0.34%  pace_quic_trans  pace_quic_transport   [.] pace::udp::(anonymous namespace)::decode_control(msghdr&)
     0.34%  pace_quic_trans  pace_quic_transport   [.] gcm_init
     0.34%  pace_quic_trans  pace_quic_transport   [.] pace::quic::wire::varint(std::vector<unsigned char, std::allocator<unsigned char> >&, unsigned long)
     0.34%  pace_quic_trans  [kernel.kallsyms]     [k] handle_softirqs
     0.34%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::(anonymous namespace)::send_packets(pace::quic::native::(anonymous namespace)::send_packets(std::shared_ptr<pace::quic::native::engine>)::_ZN4pace4quic6native12_GLOBAL__N_112send_packetsESt10shared_ptrINS1_6engineEE.Frame*) [clone .actor]
     0.34%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::stream::read_some(pace::quic::native::stream::read_some(std::span<std::byte, 18446744073709551615ul>)::_ZN4pace4quic6native6stream9read_someESt4spanISt4byteLm18446744073709551615EE.Frame*) [clone .actor]
     0.34%  pace_quic_trans  pace_quic_transport   [.] pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::{lambda(pace::io_context&, pace::udp::endpoint, unsigned int)#1}::operator()(pace::io_context&, pace::udp::endpoint, unsigned int)::{lambda(void*, std::span<std::byte, 18446744073709551615ul>, pace::udp::packet_info&)#1}::operator()(pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::{lambda(pace::io_context&, pace::udp::endpoint, unsigned int)#1}::operator()(pace::io_context&, pace::udp::endpoint, unsigned int)::{lambda(void*, std::span<std::byte, 18446744073709551615ul>, pace::udp::packet_info&)#1}::operator()(void*, std::span<std::byte, 18446744073709551615ul>, pace::udp::packet_info&) const::_ZZZN4pace4quic13engine_access7factoryINS0_16default_policiesEZNS1_7factoryIS3_EENS0_6native14policy_factoryEvEUlvE_ZNS1_7factoryIS3_S7_EES6_T0_NSt11conditionalIX9is_same_vINT_9packet_ioENS0_2io8injectedEEESt8optionalISE_EDnE4typeEEUlvE_EES6_S9_SI_T1_ENUlRNS_10io_contextENS_3udp8endpointEjE_clESM_SO_jENKUlPvSt4spanISt4byteLm18446744073709551615EERNSN_11packet_infoEE_clESQ_ST_SV_.Frame*) [clone .actor]
     0.34%  pace_quic_trans  pace_quic_transport   [.] CRYPTO_THREAD_get_local
     0.34%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::outgoing_packet::outgoing_packet(pace::quic::native::outgoing_packet&&)
     0.34%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::stream::write_all(pace::quic::native::stream::write_all(std::span<std::byte const, 18446744073709551615ul>)::_ZN4pace4quic6native6stream9write_allESt4spanIKSt4byteLm18446744073709551615EE.Frame*) [clone .actor]
     0.34%  pace_quic_trans  pace_quic_transport   [.] EVP_DecryptUpdate
     0.34%  pace_quic_trans  libc.so.6             [.] 0x000000000016b595
     0.34%  pace_quic_trans  [kernel.kallsyms]     [k] udp_sendmsg
     0.34%  pace_quic_trans  [kernel.kallsyms]     [k] entry_SYSCALL_64_after_hwframe
     0.34%  pace_quic_trans  [kernel.kallsyms]     [k] ____sys_recvmsg
     0.34%  pace_quic_trans  pace_quic_transport   [.] pace::quic::wire::protection::seal(std::span<unsigned char, 18446744073709551615ul>, unsigned long, unsigned long, unsigned int)
     0.34%  pace_quic_trans  [kernel.kallsyms]     [k] is_vmalloc_addr
     0.33%  pace_quic_trans  libstdc++.so.6.0.33   [.] std::_Rb_tree_insert_and_rebalance(bool, std::_Rb_tree_node_base*, std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)
     0.33%  pace_quic_trans  [vdso]                [.] __vdso_clock_gettime
     0.33%  pace_quic_trans  pace_quic_transport   [.] EVP_CIPHER_get_block_size
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] fpregs_assert_state_consistent
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] inet_lookup_reuseport
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] net_rx_action
     0.26%  pace_quic_trans  libc.so.6             [.] 0x000000000008f3cd
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] memset_orig
     0.26%  pace_quic_trans  pace_quic_transport   [.] void pace::quic::native::connection_state::handle<false>(pace::quic::wire::kind, pace::quic::wire::frame const&)
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] do_syscall_64
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] kfree
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] apparmor_socket_sock_rcv_skb
     0.26%  pace_quic_trans  libc.so.6             [.] 0x000000000008f3a7
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] __task_pid_nr_ns
     0.26%  pace_quic_trans  pace_quic_transport   [.] aesni_set_encrypt_key
     0.26%  pace_quic_trans  pace_quic_transport   [.] ossl_gcm_stream_update
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] __rcu_read_unlock
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] copy_msghdr_from_user
     0.26%  pace_quic_trans  pace_quic_transport   [.] pace::io_context::stopped() const
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] do_softirq.part.0
     0.26%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::(anonymous namespace)::outgoing_live(pace::quic::native::engine const&, pace::quic::native::outgoing_packet const&)
     0.26%  pace_quic_trans  pace_quic_transport   [.] ossl_drbg_get_ctx_params_no_lock
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] ip_output
     0.26%  pace_quic_trans  pace_quic_transport   [.] operator delete(void*, unsigned long)@plt
     0.26%  pace_quic_trans  pace_quic_transport   [.] pace::udp::(anonymous namespace)::message_buffer::decode(pace::net::socket_address&, bool&, pace::udp::packet_info*)
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] __dev_queue_xmit
     0.26%  pace_quic_trans  pace_quic_transport   [.] pace::quic::wire::reader::varint()
     0.26%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::connection_state::stream_frame(pace::quic::wire::frame const&, bool)
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] __check_heap_object
     0.26%  pace_quic_trans  libstdc++.so.6.0.33   [.] operator delete(void*)
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] __skb_try_recv_from_queue
     0.25%  pace_quic_trans  [kernel.kallsyms]     [k] x64_sys_call
     0.25%  pace_quic_trans  pace_quic_transport   [.] EVP_EncryptFinal_ex
     0.25%  pace_quic_trans  [kernel.kallsyms]     [k] ep_poll_callback
     0.25%  pace_quic_trans  libstdc++.so.6.0.33   [.] std::_Rb_tree_rebalance_for_erase(std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)
     0.25%  pace_quic_trans  libc.so.6             [.] 0x000000000008f3a8
     0.25%  pace_quic_trans  libc.so.6             [.] 0x000000000009ed80
     0.25%  pace_quic_trans  [kernel.kallsyms]     [k] __sk_mem_reduce_allocated
     0.25%  pace_quic_trans  [kernel.kallsyms]     [k] ep_item_poll.isra.0
     0.25%  pace_quic_trans  libc.so.6             [.] 0x000000000016b682
     0.25%  pace_quic_trans  [kernel.kallsyms]     [k] udp_queue_rcv_one_skb
     0.25%  pace_quic_trans  pace_quic_transport   [.] pace::udp::socket::send_to(pace::udp::socket::send_to(std::span<std::byte const, 18446744073709551615ul>, pace::udp::endpoint, pace::udp::packet_info)::_ZN4pace3udp6socket7send_toESt4spanIKSt4byteLm18446744073709551615EENS0_8endpointENS0_11packet_infoE.Frame*) [clone .actor]
     0.25%  pace_quic_trans  [kernel.kallsyms]     [k] __ip_finish_output
     0.25%  pace_quic_trans  pace_quic_transport   [.] ossl_cipher_hw_generic_ctr
     0.25%  pace_quic_trans  pace_quic_transport   [.] ctr_update
     0.24%  pace_quic_trans  [kernel.kallsyms]     [k] prandom_u32_state
     0.21%  pace_quic_trans  [kernel.kallsyms]     [k] __irqentry_text_end


#
# (Tip: To record every process run by a user: perf record -u <user>)
#
