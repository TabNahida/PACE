# To display the perf.data header info, please use --header/--header-only options.
#
#
# Total Lost Samples: 0
#
# Samples: 812  of event 'cycles:P'
# Event count (approx.): 1056884218
#
# Overhead  Command          Shared Object         Symbol                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         
# ........  ...............  ....................  .......................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................
#
     6.36%  pace_quic_trans  [kernel.kallsyms]     [k] entry_SYSRETQ_unsafe_stack
     4.76%  pace_quic_trans  pace_quic_transport   [.] _aesni_ctr32_ghash_6x
     2.88%  pace_quic_trans  [kernel.kallsyms]     [k] syscall_return_via_sysret
     2.76%  pace_quic_trans  pace_quic_transport   [.] read_checked(read_checked(pace::quic::native::stream&, unsigned long, char)::_Z12read_checkedRN4pace4quic6native6streamEmc.Frame*) [clone .actor]
     1.75%  pace_quic_trans  [kernel.kallsyms]     [k] entry_SYSCALL_64
     1.26%  pace_quic_trans  [kernel.kallsyms]     [k] rep_movs_alternative
     1.25%  pace_quic_trans  libc.so.6             [.] cfree
     1.24%  pace_quic_trans  pace_quic_transport   [.] inc_128
     1.15%  pace_quic_trans  [kernel.kallsyms]     [k] __virt_addr_valid
     1.13%  pace_quic_trans  [vdso]                [.] __vdso_clock_gettime
     1.11%  pace_quic_trans  pace_quic_transport   [.] evp_cipher_init_internal
     0.99%  pace_quic_trans  [kernel.kallsyms]     [k] memset_orig
     0.98%  pace_quic_trans  [kernel.kallsyms]     [k] fdget
     0.86%  pace_quic_trans  pace_quic_transport   [.] EVP_EncryptUpdate
     0.76%  pace_quic_trans  pace_quic_transport   [.] aesni_set_encrypt_key
     0.75%  pace_quic_trans  pace_quic_transport   [.] ossl_param_construct
     0.73%  pace_quic_trans  [kernel.kallsyms]     [k] __check_object_size
     0.72%  pace_quic_trans  [kernel.kallsyms]     [k] aa_inet_msg_perm
     0.65%  pace_quic_trans  [kernel.kallsyms]     [k] __sys_recvmsg
     0.64%  pace_quic_trans  pace_quic_transport   [.] pace::udp::socket::send_impl(pace::udp::socket::send_impl<false>(std::span<std::byte const, 18446744073709551615ul>, pace::udp::endpoint, pace::udp::packet_info const*)::_ZN4pace3udp6socket9send_implILb0EEENS_4taskINSt11conditionalIXT_ENS_6resultImEEmE4typeEEESt4spanIKSt4byteLm18446744073709551615EENS0_8endpointEPKNS0_11packet_infoE.Frame*) [clone .actor]
     0.63%  pace_quic_trans  [kernel.kallsyms]     [k] do_syscall_64
     0.63%  pace_quic_trans  [kernel.kallsyms]     [k] fib_table_lookup
     0.63%  pace_quic_trans  pace_quic_transport   [.] bool pace::quic::native::connection_state::send_packet<false>(pace::quic::wire::kind, std::span<unsigned char const, 18446744073709551615ul>, std::shared_ptr<pace::quic::native::transmission>, pace::quic::native::path_view const*, std::span<unsigned char const, 18446744073709551615ul>, pace::quic::native::packet_probe, std::chrono::time_point<std::chrono::_V2::steady_clock, std::chrono::duration<long, std::ratio<1l, 1000000000l> > >)
     0.62%  pace_quic_trans  pace_quic_transport   [.] void pace::quic::native::connection_state::receive<false>(pace::quic::wire::header const&, std::span<unsigned char const, 18446744073709551615ul>, pace::quic::native::path_view)
     0.62%  pace_quic_trans  pace_quic_transport   [.] _aesni_ctr32_6x
     0.62%  pace_quic_trans  [kernel.kallsyms]     [k] __dev_queue_xmit
     0.62%  pace_quic_trans  [kernel.kallsyms]     [k] udp_sendmsg
     0.62%  pace_quic_trans  [kernel.kallsyms]     [k] __check_heap_object
     0.61%  pace_quic_trans  [kernel.kallsyms]     [k] __alloc_skb
     0.61%  pace_quic_trans  pace_quic_transport   [.] aesni_encrypt
     0.51%  pace_quic_trans  [kernel.kallsyms]     [k] __srcu_read_unlock
     0.51%  pace_quic_trans  [kernel.kallsyms]     [k] _copy_from_user
     0.51%  pace_quic_trans  [kernel.kallsyms]     [k] _copy_from_iter
     0.50%  pace_quic_trans  [kernel.kallsyms]     [k] _find_next_bit
     0.50%  pace_quic_trans  [kernel.kallsyms]     [k] udp_recvmsg
     0.50%  pace_quic_trans  pace_quic_transport   [.] ossl_tolower
     0.49%  pace_quic_trans  [kernel.kallsyms]     [k] kfree
     0.49%  pace_quic_trans  [kernel.kallsyms]     [k] __ip_append_data
     0.49%  pace_quic_trans  libc.so.6             [.] 0x000000000016b682
     0.48%  pace_quic_trans  [kernel.kallsyms]     [k] __raw_callee_save___pv_queued_spin_unlock
     0.39%  pace_quic_trans  pace_quic_transport   [.] pace::quic::wire::protection::open(std::span<unsigned char const, 18446744073709551615ul>, unsigned long, unsigned long, unsigned int)
     0.39%  pace_quic_trans  [kernel.kallsyms]     [k] ip_output
     0.39%  pace_quic_trans  pace_quic_transport   [.] void pace::quic::native::engine::receive<false>(pace::quic::native::socket_binding const&, pace::udp::endpoint const&, std::span<unsigned char const, 18446744073709551615ul>, unsigned int, pace::udp::packet_info const*)
     0.39%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::assembler::pop()
     0.39%  pace_quic_trans  pace_quic_transport   [.] _aesni_encrypt3
     0.38%  pace_quic_trans  [kernel.kallsyms]     [k] ep_item_poll.isra.0
     0.38%  pace_quic_trans  pace_quic_transport   [.] CRYPTO_gcm128_decrypt_ctr32
     0.38%  pace_quic_trans  pace_quic_transport   [.] void pace::quic::native::connection_state::flush<false>()
     0.38%  pace_quic_trans  [kernel.kallsyms]     [k] __sys_sendmsg
     0.38%  pace_quic_trans  pace_quic_transport   [.] drbg_ctr_generate
     0.38%  pace_quic_trans  [kernel.kallsyms]     [k] kmalloc_size_roundup
     0.38%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::connection_state::send_stream(pace::quic::native::stream_buffer&, std::span<unsigned char const, 18446744073709551615ul>, bool, pace::quic::wire::kind)
     0.38%  pace_quic_trans  pace_quic_transport   [.] pace::promise_base::operator new(unsigned long)
     0.38%  pace_quic_trans  pace_quic_transport   [.] pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::port::send(pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::port::send(std::span<std::byte const, 18446744073709551615ul>, pace::udp::endpoint, bool, pace::udp::packet_info const*)::_ZZN4pace4quic13engine_access7factoryINS0_16default_policiesEZNS1_7factoryIS3_EENS0_6native14policy_factoryEvEUlvE_ZNS1_7factoryIS3_S7_EES6_T0_NSt11conditionalIX9is_same_vINT_9packet_ioENS0_2io8injectedEEESt8optionalISE_EDnE4typeEEUlvE_EES6_S9_SI_T1_EN4port4sendESt4spanIKSt4byteLm18446744073709551615EENS_3udp8endpointEbPKNSQ_11packet_infoE.Frame*) [clone .actor]
     0.38%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::(anonymous namespace)::send_packets(pace::quic::native::(anonymous namespace)::send_packets(std::shared_ptr<pace::quic::native::engine>)::_ZN4pace4quic6native12_GLOBAL__N_112send_packetsESt10shared_ptrINS1_6engineEE.Frame*) [clone .actor]
     0.38%  pace_quic_trans  [kernel.kallsyms]     [k] _raw_spin_lock_bh
     0.38%  pace_quic_trans  pace_quic_transport   [.] gcm_ghash_avx
     0.37%  pace_quic_trans  [kernel.kallsyms]     [k] ip_finish_output2
     0.37%  pace_quic_trans  [kernel.kallsyms]     [k] skb_set_owner_w
     0.37%  pace_quic_trans  pace_quic_transport   [.] pace::udp::(anonymous namespace)::encode_control(pace::udp::(anonymous namespace)::control_buffer&, pace::udp::packet_info const&, pace::address_family)
     0.36%  pace_quic_trans  pace_quic_transport   [.] ossl_param_find_pidx
     0.36%  pace_quic_trans  [kernel.kallsyms]     [k] process_backlog
     0.36%  pace_quic_trans  pace_quic_transport   [.] aesni_ecb_encrypt
     0.36%  pace_quic_trans  pace_quic_transport   [.] void pace::quic::native::connection_state::ack<false>(pace::quic::wire::kind, pace::quic::wire::frame const&, bool, unsigned int)
     0.36%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::(anonymous namespace)::receive_packets(pace::quic::native::(anonymous namespace)::receive_packets<false>(std::weak_ptr<pace::quic::native::engine>, pace::quic::native::socket_binding)::_ZN4pace4quic6native12_GLOBAL__N_115receive_packetsILb0EEENS_4taskIvEESt8weak_ptrINS1_6engineEENS1_14socket_bindingE.Frame*) [clone .actor]
     0.34%  pace_quic_trans  libc.so.6             [.] malloc
     0.30%  pace_quic_trans  pace_quic_transport   [.] ossl_fnv1a_hash
     0.27%  pace_quic_trans  pace_quic_transport   [.] OSSL_PARAM_locate
     0.26%  pace_quic_trans  pace_quic_transport   [.] EVP_CIPHER_get_block_size
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] datagram_poll_queue
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] ip_rcv_finish_core
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] __rcu_read_lock
     0.26%  pace_quic_trans  libc.so.6             [.] clock_gettime
     0.26%  pace_quic_trans  pace_quic_transport   [.] gcm_cipher_internal
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] ip_rcv_core
     0.26%  pace_quic_trans  pace_quic_transport   [.] ossl_cipher_generic_block_update
     0.26%  pace_quic_trans  pace_quic_transport   [.] pace::io_context::run_loop()
     0.26%  pace_quic_trans  libc.so.6             [.] 0x000000000008f3a7
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] ___sys_sendmsg
     0.26%  pace_quic_trans  libc.so.6             [.] 0x000000000009eb1d
     0.26%  pace_quic_trans  pace_quic_transport   [.] pace::net::parse_socket_address(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> > const&, unsigned short, pace::address_family, unsigned int)
     0.26%  pace_quic_trans  pace_quic_transport   [.] memcpy@plt
     0.26%  pace_quic_trans  pace_quic_transport   [.] asn1_string_canon
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] enqueue_to_backlog
     0.26%  pace_quic_trans  libc.so.6             [.] 0x00000000000a01bc
     0.26%  pace_quic_trans  pace_quic_transport   [.] ossl_cipher_hw_generic_ctr
     0.26%  pace_quic_trans  libc.so.6             [.] 0x000000000016b6c3
     0.26%  pace_quic_trans  pace_quic_transport   [.] EVP_CipherUpdate
     0.26%  pace_quic_trans  pace_quic_transport   [.] pace::socket_completion_access::enabled(pace::io_context const&, bool)
     0.26%  pace_quic_trans  [kernel.kallsyms]     [k] udp_send_skb
     0.26%  pace_quic_trans  libc.so.6             [.] 0x000000000016b500
     0.26%  pace_quic_trans  libc.so.6             [.] 0x000000000009eda5
     0.26%  pace_quic_trans  pace_quic_transport   [.] pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::{lambda(pace::io_context&, pace::udp::endpoint, unsigned int)#1}::operator()(pace::io_context&, pace::udp::endpoint, unsigned int)::{lambda(void*, std::span<std::byte, 18446744073709551615ul>, pace::udp::packet_info&)#1}::operator()(pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::{lambda(pace::io_context&, pace::udp::endpoint, unsigned int)#1}::operator()(pace::io_context&, pace::udp::endpoint, unsigned int)::{lambda(void*, std::span<std::byte, 18446744073709551615ul>, pace::udp::packet_info&)#1}::operator()(void*, std::span<std::byte, 18446744073709551615ul>, pace::udp::packet_info&) const::_ZZZN4pace4quic13engine_access7factoryINS0_16default_policiesEZNS1_7factoryIS3_EENS0_6native14policy_factoryEvEUlvE_ZNS1_7factoryIS3_S7_EES6_T0_NSt11conditionalIX9is_same_vINT_9packet_ioENS0_2io8injectedEEESt8optionalISE_EDnE4typeEEUlvE_EES6_S9_SI_T1_ENUlRNS_10io_contextENS_3udp8endpointEjE_clESM_SO_jENKUlPvSt4spanISt4byteLm18446744073709551615EERNSN_11packet_infoEE_clESQ_ST_SV_.Frame*) [clone .actor]
     0.25%  pace_quic_trans  libstdc++.so.6.0.33   [.] operator delete(void*)
     0.25%  pace_quic_trans  pace_quic_transport   [.] ossl_gcm_stream_update
     0.25%  pace_quic_trans  pace_quic_transport   [.] pace::udp::socket::send_to(pace::udp::socket::send_to(std::span<std::byte const, 18446744073709551615ul>, pace::udp::endpoint, pace::udp::packet_info)::_ZN4pace3udp6socket7send_toESt4spanIKSt4byteLm18446744073709551615EENS0_8endpointENS0_11packet_infoE.Frame*) [clone .actor]
     0.25%  pace_quic_trans  [kernel.kallsyms]     [k] xfrm_lookup_route
     0.25%  pace_quic_trans  [kernel.kallsyms]     [k] validate_xmit_skb
     0.25%  pace_quic_trans  pace_quic_transport   [.] pace::udp::(anonymous namespace)::decode_control(msghdr&)
     0.25%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::(anonymous namespace)::outgoing_live(pace::quic::native::engine const&, pace::quic::native::outgoing_packet const&)
     0.25%  pace_quic_trans  pace_quic_transport   [.] asn1_d2i_ex_primitive
     0.25%  pace_quic_trans  pace_quic_transport   [.] CRYPTO_gcm128_aad
     0.25%  pace_quic_trans  [kernel.kallsyms]     [k] net_rx_action
     0.25%  pace_quic_trans  [kernel.kallsyms]     [k] sock_alloc_send_pskb
     0.25%  pace_quic_trans  pace_quic_transport   [.] CRYPTO_gcm128_setiv
     0.25%  pace_quic_trans  pace_quic_transport   [.] cipher_generic_init_internal
     0.25%  pace_quic_trans  pace_quic_transport   [.] asn1_ex_i2c
     0.25%  pace_quic_trans  pace_quic_transport   [.] CRYPTO_gcm128_encrypt_ctr32
     0.25%  pace_quic_trans  libstdc++.so.6.0.33   [.] operator delete(void*)@plt
     0.25%  pace_quic_trans  [kernel.kallsyms]     [k] ip_make_skb
     0.25%  pace_quic_trans  libc.so.6             [.] 0x000000000016b6b0
     0.25%  pace_quic_trans  pace_quic_transport   [.] cipher_hw_aesni_initkey
     0.25%  pace_quic_trans  pace_quic_transport   [.] pace::quic::wire::varint(std::vector<unsigned char, std::allocator<unsigned char> >&, unsigned long)
     0.25%  pace_quic_trans  pace_quic_transport   [.] gcm_init
     0.25%  pace_quic_trans  [kernel.kallsyms]     [k] ep_poll_callback
     0.25%  pace_quic_trans  [kernel.kallsyms]     [k] copy_msghdr_from_user
     0.25%  pace_quic_trans  [kernel.kallsyms]     [k] _raw_spin_lock_irqsave
     0.24%  pace_quic_trans  libc.so.6             [.] 0x000000000005a27f
     0.24%  pace_quic_trans  pace_quic_transport   [.] void pace::quic::native::connection_state::frames<false>(pace::quic::wire::kind, pace::quic::wire::plaintext const&, unsigned long, pace::quic::native::path_view)
     0.24%  pace_quic_trans  libstdc++.so.6.0.33   [.] std::_Rb_tree_insert_and_rebalance(bool, std::_Rb_tree_node_base*, std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)
     0.24%  pace_quic_trans  pace_quic_transport   [.] pace::quic::wire::reader::varint()
     0.24%  pace_quic_trans  [kernel.kallsyms]     [k] __udp_enqueue_schedule_skb
     0.24%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::connection_state::bundle(pace::quic::native::packet_space const&, unsigned long) const
     0.24%  pace_quic_trans  pace_quic_transport   [.] aesni_gcm_encrypt
     0.24%  pace_quic_trans  pace_quic_transport   [.] ossl_asn1_item_embed_free
     0.24%  pace_quic_trans  libstdc++.so.6.0.33   [.] std::_Rb_tree_rebalance_for_erase(std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)
     0.24%  pace_quic_trans  [kernel.kallsyms]     [k] entry_SYSCALL_64_after_hwframe
     0.24%  pace_quic_trans  pace_quic_transport   [.] pace::quic::wire::protection::seal(std::span<unsigned char, 18446744073709551615ul>, unsigned long, unsigned long, unsigned int)
     0.24%  pace_quic_trans  [kernel.kallsyms]     [k] ip_route_output_flow
     0.24%  pace_quic_trans  [kernel.kallsyms]     [k] ____sys_sendmsg
     0.24%  pace_quic_trans  pace_quic_transport   [.] EVP_DecodeUpdate
     0.24%  pace_quic_trans  pace_quic_transport   [.] ctr_update
     0.23%  pace_quic_trans  pace_quic_transport   [.] void pace::quic::native::connection_state::timeout<false>()
     0.23%  pace_quic_trans  pace_quic_transport   [.] pace::crypto::aead::seal(std::span<unsigned char const, 12ul>, std::span<unsigned char const, 18446744073709551615ul>, std::span<unsigned char, 18446744073709551615ul>)
     0.23%  pace_quic_trans  [kernel.kallsyms]     [k] lruvec_stat_mod_folio
     0.22%  pace_quic_trans  pace_quic_transport   [.] ossl_drbg_get_ctx_params_no_lock
     0.22%  pace_quic_trans  pace_quic_transport   [.] pace::crypto::(anonymous namespace)::keep_pem_file(std::vector<std::unique_ptr<x509_st, void (*)(x509_st*)>, std::allocator<std::unique_ptr<x509_st, void (*)(x509_st*)> > >&, std::filesystem::__cxx11::path const&)
     0.21%  pace_quic_trans  pace_quic_transport   [.] ossl_bsearch


#
# (Tip: Order by the overhead of source file name and line number: perf report -s srcline)
#
