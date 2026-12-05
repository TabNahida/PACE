# To display the perf.data header info, please use --header/--header-only options.
#
#
# Total Lost Samples: 0
#
# Samples: 17K of event 'cycles'
# Event count (approx.): 44903205505
#
# Overhead  Command          Shared Object        Symbol                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               
# ........  ...............  ...................  .....................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................
#
     4.94%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSRETQ_unsafe_stack
     1.71%  pace_http_gatew  pace_http_gateway    [.] pace::http::detail::invoke_handler(pace::http::detail::invoke_handler<pace::http::static_files>(std::shared_ptr<pace::http::static_files>, pace::http::request)::_ZN4pace4http6detail14invoke_handlerINS0_12static_filesEEENS_4taskINS0_8responseEEESt10shared_ptrIT_ENS0_7requestE.Frame*) [clone .actor]
     1.64%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64
     1.57%  pace_http_gatew  [kernel.kallsyms]    [k] syscall_return_via_sysret
     1.57%  pace_http_gatew  libc.so.6            [.] malloc
     1.54%  pace_http_gatew  [kernel.kallsyms]    [k] rep_movs_alternative
     1.45%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_ack
     1.32%  pace_http_gatew  pace_http_gateway    [.] pace::detail::content_hash(std::basic_string_view<char, std::char_traits<char> >)
     1.31%  pace_http_gatew  libc.so.6            [.] cfree
     1.14%  pace_http_gatew  pace_http_gateway    [.] pace::http::static_files::implementation::load(std::vector<std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >, std::allocator<std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> > > >)
     1.14%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::encode_response(pace::http::response const&, bool, bool, bool, std::optional<unsigned long>) [clone .isra.0]
     1.09%  pace_http_gatew  [kernel.kallsyms]    [k] clear_highpages_kasan_tagged
     1.06%  pace_http_gatew  pace_http_gateway    [.] std::_Function_handler<pace::task<pace::http::response> (pace::http::request), pace::http::make_handler<pace::http::static_files>(pace::http::static_files&&)::{lambda(pace::http::request)#1}>::_M_invoke(std::_Any_data const&, pace::http::request&&)
     0.92%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::parse_framing(std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > const&, std::basic_string_view<char, std::char_traits<char> >, bool)
     0.87%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_sendmsg_locked
     0.82%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::read_request_head(pace::http::(anonymous namespace)::read_request_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::limits, bool&)::_ZN4pace4http12_GLOBAL__N_117read_request_headINS_3tcp6streamEEENS_4taskISt8optionalINS1_14parsed_requestEEEERT_RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEENS0_6limitsERb.Frame*) [clone .actor]
     0.81%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::process_connection(pace::http::(anonymous namespace)::process_connection<pace::tcp::stream, std::function<pace::task<pace::http::response> (pace::http::request)> >(pace::tcp::stream&, std::function<pace::task<pace::http::response> (pace::http::request)> const&, pace::http::server_options const&)::_ZN4pace4http12_GLOBAL__N_118process_connectionINS_3tcp6streamESt8functionIFNS_4taskINS0_8responseEEENS0_7requestEEEEENS6_IvEERT_RKT0_RKNS0_14server_optionsE.Frame*) [clone .actor]
     0.74%  pace_http_gatew  [kernel.kallsyms]    [k] __tcp_transmit_skb
     0.70%  pace_http_gatew  pace_http_gateway    [.] pace::http::static_files::implementation::serve(pace::http::static_files::implementation::serve(std::shared_ptr<pace::http::static_files::implementation>, pace::http::request)::_ZN4pace4http12static_files14implementation5serveESt10shared_ptrIS2_ENS0_7requestE.Frame*) [clone .actor]
     0.69%  pace_http_gatew  [kernel.kallsyms]    [k] skb_defer_free_flush
     0.66%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::read_head(pace::http::(anonymous namespace)::read_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::limits, bool*)::_ZN4pace4http12_GLOBAL__N_19read_headINS_3tcp6streamEEENS_4taskISt8optionalINSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEEEERT_RSC_NS0_6limitsEPb.Frame*) [clone .actor]
     0.65%  pace_http_gatew  pace_http_gateway    [.] pace::tcp::stream::read_some(pace::tcp::stream::read_some(std::span<char, 18446744073709551615ul>)::_ZN4pace3tcp6stream9read_someESt4spanIcLm18446744073709551615EE.Frame*) [clone .actor]
     0.63%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_alloc_noprof
     0.63%  pace_http_gatew  [kernel.kallsyms]    [k] native_write_msr
     0.59%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::on_cancel(pace::cancellation_token, std::function<void (std::error_code)>)
     0.58%  pace_http_gatew  [kernel.kallsyms]    [k] skb_release_data
     0.57%  pace_http_gatew  [kernel.kallsyms]    [k] filemap_read
     0.57%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::parse_fields(std::basic_string_view<char, std::char_traits<char> >, unsigned long)
     0.56%  pace_http_gatew  [kernel.kallsyms]    [k] __raw_callee_save___pv_queued_spin_unlock
     0.56%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock_irqsave
     0.55%  pace_http_gatew  [kernel.kallsyms]    [k] ip_finish_output2
     0.55%  pace_http_gatew  pace_http_gateway    [.] pace::http::header_field& std::vector<pace::http::header_field, std::allocator<pace::http::header_field> >::emplace_back<pace::http::header_field>(pace::http::header_field&&) [clone .isra.0]
     0.54%  pace_http_gatew  pace_http_gateway    [.] pace::http::static_files::operator()(pace::http::request) const
     0.53%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::valid_token(std::basic_string_view<char, std::char_traits<char> >)
     0.52%  pace_http_gatew  [kernel.kallsyms]    [k] select_task_rq_fair
     0.52%  pace_http_gatew  pace_http_gateway    [.] pace::http::request::request(pace::http::request&&)
     0.51%  pace_http_gatew  pace_http_gateway    [.] pace::http::request::~request()
     0.50%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_alloc_node_noprof
     0.48%  pace_http_gatew  [kernel.kallsyms]    [k] fdget
     0.45%  pace_http_gatew  [kernel.kallsyms]    [k] pvclock_clocksource_read_nowd
     0.45%  pace_http_gatew  pace_http_gateway    [.] pace::tcp::stream::write_all(pace::tcp::stream::write_all(std::basic_string_view<char, std::char_traits<char> >)::_ZN4pace3tcp6stream9write_allESt17basic_string_viewIcSt11char_traitsIcEE.Frame*) [clone .actor]
     0.44%  pace_http_gatew  [kernel.kallsyms]    [k] __inet_lookup_established
     0.43%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_write_xmit
     0.42%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_schedule_loss_probe
     0.41%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_data_queue
     0.41%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_free
     0.40%  pace_http_gatew  libc.so.6            [.] 0x000000000016e35d
     0.40%  pace_http_gatew  pace_http_gateway    [.] pace::http::router::operator()(pace::http::request) const
     0.40%  pace_http_gatew  [kernel.kallsyms]    [k] __memcg_slab_post_alloc_hook
     0.40%  pace_http_gatew  [kernel.kallsyms]    [k] x64_sys_call
     0.37%  pace_http_gatew  [kernel.kallsyms]    [k] net_rx_action
     0.36%  pace_http_gatew  [kernel.kallsyms]    [k] ep_poll_callback
     0.36%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_rcv_established
     0.36%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::validate_output_field(pace::http::header_field const&)
     0.36%  pace_http_gatew  [kernel.kallsyms]    [k] mod_memcg_state
     0.34%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::parse_field(std::basic_string_view<char, std::char_traits<char> >)
     0.34%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64_safe_stack
     0.34%  pace_http_gatew  [kernel.kallsyms]    [k] __virt_addr_valid
     0.34%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::append(char const*, unsigned long)
     0.34%  pace_http_gatew  [kernel.kallsyms]    [k] aa_inet_msg_perm
     0.33%  pace_http_gatew  [kernel.kallsyms]    [k] fsnotify_open_perm_and_set_mode
     0.33%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::~response()
     0.33%  pace_http_gatew  [kernel.kallsyms]    [k] try_to_wake_up
     0.32%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::write_response(pace::http::(anonymous namespace)::write_response<pace::tcp::stream>(pace::tcp::stream&, std::variant<pace::http::response, pace::http::streaming_response>&, bool&, bool, bool, pace::http::server_options const&)::_ZN4pace4http12_GLOBAL__N_114write_responseINS_3tcp6streamEEENS_4taskIbEERT_RSt7variantIJNS0_8responseENS0_18streaming_responseEEERbbbRKNS0_14server_optionsE.Frame*) [clone .actor]
     0.32%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::cancellation_handle::cancel()
     0.31%  pace_http_gatew  [kernel.kallsyms]    [k] path_openat
     0.31%  pace_http_gatew  [kernel.kallsyms]    [k] __wake_up_common
     0.31%  pace_http_gatew  [kernel.kallsyms]    [k] bpf_get_current_cgroup_id
     0.31%  pace_http_gatew  [kernel.kallsyms]    [k] __netif_receive_skb_core.constprop.0
     0.30%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::arm(pace::io_context::io_awaiter&, std::__n4861::coroutine_handle<void>)
     0.30%  pace_http_gatew  [kernel.kallsyms]    [k] __smp_call_single_queue
     0.30%  pace_http_gatew  [kernel.kallsyms]    [k] __rcu_read_unlock
     0.29%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::append(char const*)
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] ip_rcv_finish_core
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] do_dentry_open
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] ttwu_queue_wakelist
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_ack_update_rtt
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] memset_orig
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] do_syscall_64
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] skb_attempt_defer_free
     0.27%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::run()
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] __rcu_read_lock
     0.26%  pace_http_gatew  pace_http_gateway    [.] std::_Function_handler<pace::task<pace::http::response> (pace::http::request), pace::http::router>::_M_invoke(std::_Any_data const&, pace::http::request&&)
     0.26%  pace_http_gatew  pace_http_gateway    [.] pace::cancellation_token::error() const
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] vfs_read
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] ip_finish_output
     0.25%  pace_http_gatew  [ext4]               [k] ext4_file_open
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] ip_skb_dst_mtu
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] ip_protocol_deliver_rcu
     0.24%  pace_http_gatew  [kernel.kallsyms]    [k] __memcg_slab_free_hook
     0.24%  pace_http_gatew  [kernel.kallsyms]    [k] __sys_sendto
     0.24%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::_V2::system_category()
     0.24%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::equal_ci(std::basic_string_view<char, std::char_traits<char> >, std::basic_string_view<char, std::char_traits<char> >)
     0.24%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_v4_rcv
     0.23%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_replace_aux(unsigned long, unsigned long, unsigned long, char) [clone .isra.0]
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] try_charge_memcg
     0.23%  pace_http_gatew  libc.so.6            [.] 0x000000000016c053
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] __list_del_entry_valid_or_report
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] ip_output
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_recvmsg_locked
     0.23%  pace_http_gatew  pace_http_gateway    [.] std::_Optional_payload_base<pace::http::(anonymous namespace)::parsed_request>::_M_move_assign(std::_Optional_payload_base<pace::http::(anonymous namespace)::parsed_request>&&)
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] __fput
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] __dev_queue_xmit
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] kvm_clock_get_cycles
     0.22%  pace_http_gatew  pace_http_gateway    [.] pace::task<std::optional<pace::http::(anonymous namespace)::parsed_request> >::awaiter::await_resume()
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] x2apic_send_IPI
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] cp_new_stat
     0.21%  pace_http_gatew  [ext4]               [k] ext4_release_file
     0.21%  pace_http_gatew  pace_http_gateway    [.] pace::detail::cancellation_registration::~cancellation_registration()
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] __check_object_size
     0.21%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_mutate(unsigned long, unsigned long, char const*, unsigned long)
     0.21%  pace_http_gatew  pace_http_gateway    [.] std::enable_if<((__exactly_once<std::_Nth_type<__accepted_index<pace::http::response&&>, pace::http::response, pace::http::streaming_response>::type>)&&(is_constructible_v<std::_Nth_type<__accepted_index<pace::http::response&&>, pace::http::response, pace::http::streaming_response>::type, pace::http::response>))&&(is_assignable_v<std::_Nth_type<__accepted_index<pace::http::response&&>, pace::http::response, pace::http::streaming_response>::type&, pace::http::response>), std::variant<pace::http::response, pace::http::streaming_response>&>::type std::variant<pace::http::response, pace::http::streaming_response>::operator=<pace::http::response>(pace::http::response&&) [clone .isra.0]
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] copy_from_kernel_nofault
     0.21%  pace_http_gatew  pace_http_gateway    [.] pace::task<pace::http::response>::awaiter::await_resume()
     0.21%  pace_http_gatew  [ext4]               [k] ext4_getattr
     0.20%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_replace(unsigned long, unsigned long, char const*, unsigned long)
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] cubictcp_acked
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] __account_obj_stock
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_current_mss
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_event_new_data_sent
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] __fsnotify_parent
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] __local_bh_enable_ip
     0.19%  pace_http_gatew  [ext4]               [k] ext4_file_getattr
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] __check_heap_object
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] sk_filter_trim_cap
     0.19%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::response(pace::http::response&&)
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] choose_idle_cpu
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] __ip_queue_xmit
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] __skb_datagram_iter
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] __css_rstat_updated
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] ep_autoremove_wake_function
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] kmalloc_reserve
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] link_path_walk
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] tomoyo_path_perm
     0.18%  pace_http_gatew  libc.so.6            [.] 0x000000000008f3a7
     0.18%  pace_http_gatew  pace_http_gateway    [.] bool std::operator==<char, std::char_traits<char>, std::allocator<char> >(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> > const&, char const*)
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] handle_softirqs
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] mntput
     0.18%  pace_http_gatew  libc.so.6            [.] 0x000000000016b6b4
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] ep_item_poll.isra.0
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] __mod_timer
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] fpregs_assert_state_consistent
     0.18%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::_Rb_tree_rebalance_for_erase(std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] __xfrm_policy_check2.constprop.0
     0.18%  pace_http_gatew  pace_http_gateway    [.] std::__shared_count<(__gnu_cxx::_Lock_policy)2>::operator=(std::__shared_count<(__gnu_cxx::_Lock_policy)2> const&) [clone .isra.0]
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] do_softirq.part.0
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] __legitimize_mnt
     0.18%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::basic_string(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&&)
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] ip_rcv_core
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock
     0.17%  pace_http_gatew  libstdc++.so.6.0.33  [.] operator new(unsigned long)
     0.17%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::basic_string<std::allocator<char> >(char const*, std::allocator<char> const&) [clone .constprop.0]
     0.17%  pace_http_gatew  libc.so.6            [.] __send
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] __sys_recvfrom
     0.17%  pace_http_gatew  libstdc++.so.6.0.33  [.] operator delete(void*)
     0.17%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::to_string(unsigned long)
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] path_init
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] evm_file_release
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] alloc_empty_file
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] sock_def_readable
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] __srcu_read_lock
     0.16%  pace_http_gatew  libc.so.6            [.] 0x00000000000627e4
     0.16%  pace_http_gatew  pace_http_gateway    [.] std::_Optional_payload_base<pace::http::(anonymous namespace)::parsed_request>::_M_reset() [clone .part.0]
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] process_backlog
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64_after_hwframe
     0.15%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::reason(unsigned int)
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_tso_segs
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] filp_flush
     0.15%  pace_http_gatew  libc.so.6            [.] __gmtime_r
     0.15%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::response()
     0.15%  pace_http_gatew  [ext4]               [k] ext4_file_read_iter


#
# (Tip: Use --symfs <dir> if your symbol files are in non-standard locations)
#
